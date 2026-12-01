// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F (SM8250 / PM8150) XNU PE_halt_restart platform shutdown & reboot handler.
// Pre-maps PM8150 PON SPMI channel, IMEM restart_reason, and SM8250 MPM_PS_HOLD at boot
// so the final PEHaltRestart callback performs zero dynamic allocation or page-table updates.
// Disable with boot-arg j716f-halt-restart=0.
#include <stddef.h>
#include <stdint.h>

#include "J716fPowerControlCore.h"

extern uint64_t ml_io_map(uint64_t phys_addr, uint64_t size);
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern void IOLog(const char *format, ...);
extern int snprintf(char *str, size_t size, const char *format, ...);
extern int (*PE_halt_restart)(unsigned int type);
extern _Bool j716f_pmic_otg_vbus(_Bool enable) __attribute__((weak_import));

// Verified against TB-J716F stock DTB (same addresses as J716fUsbDebugCdc.h + restart@c264000).
#define PWR_IMEM_BASE                0x146BF000ULL
#define PWR_IMEM_SIZE                0x00001000ULL
#define PWR_IMEM_RESTART_REASON_OFF  0x0000065Cu
#define PWR_IMEM_REASON_NORMAL       0x77665501u
#define PWR_MPM_PS_HOLD_BASE         0x0C264000ULL
#define PWR_MPM_PS_HOLD_SIZE         0x00001000ULL

#define PWR_SPMI_CORE_BASE           0x0C440000ULL
#define PWR_SPMI_CHNLS_BASE          0x0C600000ULL
#define PWR_SPMI_OBSRVR_BASE         0x0E600000ULL
#define PWR_SPMI_CNFG_BASE           0x0C40A000ULL
#define PWR_SPMI_APID_MAP_OFF        0x0900u
#define PWR_SPMI_CNFG_OWNER_OFF      0x0700u
#define PWR_SPMI_MAX_APIDS           512u
#define PWR_SPMI_OBS_APID_STRIDE     0x0080ULL
#define PWR_SPMI_CHNL_APID_STRIDE    0x10000ULL
#define PWR_PM8150_PON_PPID          0x008u
#define PWR_PON_PS_HOLD_RESET_CTL    0x5Au
#define PWR_PON_PS_HOLD_RESET_CTL2   0x5Bu
#define PWR_PON_S2_RESET_ENABLE      0x80u
#define PWR_PON_SOFT_RB_SPARE        0x8Fu
#define PWR_PON_REASON_MASK          0xFEu

static struct j716f_power_control_state g_pwr_state = {0, 0, 0, 0};
static volatile uint32_t *g_pon_obs = 0;
static volatile uint32_t *g_pon_chnl = 0;
static volatile uint32_t *g_imem_reason = 0;
static volatile uint32_t *g_pshold = 0;
static int g_pon_apid = -1;
static int g_installed = 0;
static uint32_t g_psci_ver = 0;
static int32_t g_off_feat = -1;
static int32_t g_rst_feat = -1;

volatile uint32_t j716f_power_control_stats[4] = {0, 0, 0, 0};

static uint64_t pwr_psci_smc(uint64_t fid, uint64_t arg1) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}

static void pwr_spin_us(uint32_t usec) {
    uint64_t freq = 0, start = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0) freq = 19200000ULL;
    const uint64_t ticks = (freq * (uint64_t)usec) / 1000000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
    for (;;) {
        uint64_t now = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if ((now - start) >= ticks) break;
        __asm__ volatile("yield" ::: "memory");
    }
}

static int pwr_spmi_wait(volatile uint32_t *eng) {
    for (uint32_t i = 0; i < 100000u; ++i) {
        uint32_t st = eng[0x08u / 4u];
        if (st & 1u) return (st & 0xEu) ? 2 : 0;
    }
    return 1;
}

static void pwr_spmi_write8(volatile uint32_t *chnl, uint8_t reg, uint8_t val) {
    chnl[0x10u / 4u] = val;
    chnl[0x00u / 4u] = ((uint32_t)reg << 4);
    (void)pwr_spmi_wait(chnl);
}

static void pwr_quiesce_hardware(void) {
    if (&j716f_pmic_otg_vbus) {
        (void)j716f_pmic_otg_vbus(0);
    }
}

static void pwr_clear_reboot_reason(void) {
    if (g_pon_obs && g_pon_chnl) {
        g_pon_obs[0x00u / 4u] = (1u << 27) | ((uint32_t)PWR_PON_SOFT_RB_SPARE << 4);
        if (pwr_spmi_wait(g_pon_obs) == 0) {
            uint8_t cur = (uint8_t)g_pon_obs[0x18u / 4u];
            uint8_t next = (uint8_t)(cur & ~PWR_PON_REASON_MASK);
            pwr_spmi_write8(g_pon_chnl, PWR_PON_SOFT_RB_SPARE, next);
        }
    }
    if (g_imem_reason) {
        *g_imem_reason = PWR_IMEM_REASON_NORMAL;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void pwr_prepare_pshold(uint8_t reset_type) {
    // Mask IRQ/FIQ before mutating PM8150 PON_PS_HOLD_RESET_CTL and invoking final halt/reset.
    __asm__ volatile("msr daifset, #3\n\tdsb sy\n\tisb" ::: "memory");
    if (g_pon_chnl) {
        // Qualcomm qpnp-power-on sequence: disable S2 reset, wait >=10 sleep-clk cycles (~350us),
        // write reset type (0x04=SHUTDOWN, 0x07=HARD_RESET), re-enable S2 reset.
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL2, 0x00u);
        pwr_spin_us(1000u);
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL, reset_type & 0x0Fu);
        pwr_spmi_write8(g_pon_chnl, PWR_PON_PS_HOLD_RESET_CTL2, PWR_PON_S2_RESET_ENABLE);
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static int pwr_invoke_psci(uint32_t fid) {
    j716f_power_control_stats[3] = fid;
    __asm__ volatile("msr daifset, #3\n\tdsb sy\n\tisb" ::: "memory");
    (void)pwr_psci_smc(fid, 0);
    return -1;
}

static int pwr_drop_pshold(void) {
    if (!g_pshold) return -1;
    j716f_power_control_stats[3] = 0x5053484Cu; /* 'PSHL' */
    __asm__ volatile("msr daifset, #3\n\tdsb sy\n\tisb" ::: "memory");
    *g_pshold = 0u;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    pwr_spin_us(50000u);
    return -1;
}

static int j716f_platform_halt_restart(unsigned int type) {
    static const struct j716f_power_control_ops ops = {
        .quiesce_hardware = pwr_quiesce_hardware,
        .clear_reboot_reason = pwr_clear_reboot_reason,
        .prepare_pshold = pwr_prepare_pshold,
        .invoke_psci = pwr_invoke_psci,
        .drop_pshold = pwr_drop_pshold,
    };
    j716f_power_control_stats[2] = type;
    if (type == J716F_PE_HALT_CPU || type == J716F_PE_RESTART_CPU || type == J716F_PE_UPS_DELAY_HALT_CPU) {
        IOLog("[J716F pwr] haltRestart type=%u psci=0x%x off_f=%d rst_f=%d pon=%d pshold=%d\n",
              type, g_psci_ver, g_off_feat, g_rst_feat, g_pon_apid, g_pshold != 0);
    }
    return j716f_power_control_dispatch(type, &g_pwr_state, &ops);
}

static void pwr_premap_reboot_regs(void) {
    uint64_t core_va = ml_io_map(PWR_SPMI_CORE_BASE, 0x2000u);
    uint64_t cnfg_va = ml_io_map(PWR_SPMI_CNFG_BASE, 0x2000u);
    if (core_va && cnfg_va) {
        volatile uint32_t *core = (volatile uint32_t *)(uintptr_t)core_va;
        volatile uint32_t *cnfg = (volatile uint32_t *)(uintptr_t)cnfg_va;
        uint32_t ver = core[0];
        uint32_t apids = core[1] & 0x7FFu;
        int apid = -1;
        int owner = -1;
        if (ver >= 0x50000000u && ver < 0x70000000u && apids > 0u && apids <= PWR_SPMI_MAX_APIDS) {
            for (uint32_t i = 0; i < apids; ++i) {
                uint32_t m = core[(PWR_SPMI_APID_MAP_OFF + 4u * i) / 4u];
                if (!m || ((m >> 8) & 0xFFFu) != PWR_PM8150_PON_PPID) continue;
                int own = (int)(cnfg[(PWR_SPMI_CNFG_OWNER_OFF + 4u * i) / 4u] & 7u);
                if (apid < 0 || own == 0) {
                    apid = (int)i;
                    owner = own;
                }
            }
        }
        if (apid >= 0 && owner == 0) {
            uint64_t obs_phys = PWR_SPMI_OBSRVR_BASE + PWR_SPMI_OBS_APID_STRIDE * (uint64_t)apid;
            uint64_t obs_page = ml_io_map(obs_phys & ~0xFFFULL, 0x1000u);
            uint64_t ch_phys = PWR_SPMI_CHNLS_BASE + PWR_SPMI_CHNL_APID_STRIDE * (uint64_t)apid;
            uint64_t ch_page = ml_io_map(ch_phys, 0x1000u);
            if (obs_page && ch_page) {
                g_pon_apid = apid;
                g_pon_obs = (volatile uint32_t *)(uintptr_t)(obs_page + (obs_phys & 0xFFFu));
                g_pon_chnl = (volatile uint32_t *)(uintptr_t)ch_page;
            }
        }
    }
    uint64_t imem_va = ml_io_map(PWR_IMEM_BASE, PWR_IMEM_SIZE);
    if (imem_va) {
        g_imem_reason = (volatile uint32_t *)(uintptr_t)(imem_va + PWR_IMEM_RESTART_REASON_OFF);
    }
    uint64_t pshold_va = ml_io_map(PWR_MPM_PS_HOLD_BASE, PWR_MPM_PS_HOLD_SIZE);
    if (pshold_va) {
        g_pshold = (volatile uint32_t *)(uintptr_t)pshold_va;
    }
}

void j716f_power_control_install(void) {
    static int attempted = 0;
    if (attempted) return;
    attempted = 1;

    unsigned enabled = 1u;
    PE_parse_boot_argn("j716f-halt-restart", &enabled, sizeof(enabled));
    if (!enabled) {
        IOLog("[J716F pwr] PE_halt_restart disabled by j716f-halt-restart=0\n");
        return;
    }

    g_psci_ver = (uint32_t)pwr_psci_smc(J716F_PSCI_FID_VERSION, 0);
    g_off_feat = (int32_t)pwr_psci_smc(J716F_PSCI_FID_FEATURES, J716F_PSCI_FID_SYSTEM_OFF);
    g_rst_feat = (int32_t)pwr_psci_smc(J716F_PSCI_FID_FEATURES, J716F_PSCI_FID_SYSTEM_RESET);

    pwr_premap_reboot_regs();

    // PSCI 0.2+ implements SYSTEM_OFF and SYSTEM_RESET even if Qualcomm QTEE returns
    // NOT_SUPPORTED (-1) to PSCI_FEATURES; always allow attempting PSCI + PS_HOLD fallback.
    const int psci_ok = (g_psci_ver != 0u && g_psci_ver != 0xFFFFFFFFu) ? 1 : 0;
    g_pwr_state.off_available = (psci_ok || g_off_feat >= 0) ? 1 : 0;
    g_pwr_state.reset_available = (psci_ok || g_rst_feat >= 0) ? 1 : 0;
    g_pwr_state.pshold_available = (g_pshold != 0) ? 1 : 0;
    g_pwr_state.panicking = 0;

    int (*expected)(unsigned int) = 0;
    g_installed = __atomic_compare_exchange_n(&PE_halt_restart, &expected,
                                              j716f_platform_halt_restart, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
    j716f_power_control_stats[0] = (uint32_t)(g_installed ? 1u : 2u);
    j716f_power_control_stats[1] = (uint32_t)((g_pwr_state.off_available ? 1u : 0u) |
                                              (g_pwr_state.reset_available ? 2u : 0u) |
                                              (g_pon_chnl ? 4u : 0u) |
                                              (g_imem_reason ? 8u : 0u) |
                                              (g_pshold ? 16u : 0u));
    IOLog("[J716F pwr] PE_halt_restart %s psci=0x%x off=%d(f=%d) reset=%d(f=%d) pon_apid=%d imem=%d pshold=%d\n",
          g_installed ? "installed" : "retained",
          g_psci_ver, g_pwr_state.off_available, g_off_feat,
          g_pwr_state.reset_available, g_rst_feat,
          g_pon_apid, g_imem_reason != 0, g_pshold != 0);
}

void j716f_power_control_snapshot(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "[usb] POWER_CTL: installed=%d psci=0x%x off=%d(f=%d) reset=%d(f=%d) pon_apid=%d imem=%d pshold=%d last_type=%u last_fid=0x%x\r\n",
             g_installed, g_psci_ver, g_pwr_state.off_available, g_off_feat,
             g_pwr_state.reset_available, g_rst_feat,
             g_pon_apid, g_imem_reason != 0, g_pshold != 0,
             j716f_power_control_stats[2], j716f_power_control_stats[3]);
}
