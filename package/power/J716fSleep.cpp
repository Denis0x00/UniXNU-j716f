// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F (SM8250 / PM8150) platform sleep wake-source driver for ArmCpu PR #7
// (drivers/ArmCpu/ArmCpuSleep.h, strictly opt-in via boot-arg platform-sleep=1).
//
// Arms the PM8150 PON KPDPWR_N (Power key, PPID 0x008 bit 0) interrupt through
// SM8250 SPMI v5 + PDC pin 1 (qcom,kona-pdc @ 0x0B220000 -> GIC SPI 481 / INTID 513),
// registers the board callbacks with armcpu_sleep_register(), coordinates wake-press
// suppression with J716fButtons.c, and registers an IOPMrootDomain sleep/wake interest
// so a Power-key wake promotes cleanly to full user-active wake.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "J716fSleepCore.h"
}

// Mirrors drivers/ArmCpu/ArmCpuSleep.h ABI (verified by static_assert below).
struct armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    void (*tick)(void);
    uint32_t tick_s;
};

struct armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};

static_assert(sizeof(armcpu_sleep_board) == J716F_SLEEP_ARMCPU_BOARD_SIZE,
              "armcpu_sleep_board ABI mismatch with drivers/ArmCpu/ArmCpuSleep.h");
static_assert(sizeof(armcpu_sleep_stats) == J716F_SLEEP_ARMCPU_STATS_SIZE,
              "armcpu_sleep_stats ABI mismatch with drivers/ArmCpu/ArmCpuSleep.h");

extern "C" {
int armcpu_sleep_register(const struct armcpu_sleep_board *) __attribute__((weak_import));
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                      uint32_t *readback, uint64_t *router) __attribute__((weak_import));
void j716f_buttons_swallow_power_wake(void) __attribute__((weak_import));

// [0] stage (0 disabled, 1 probing, 2 armed+registered, -9 PDC storm masked, other negatives: failed step)
// [1] sleeps prepared, [2] power wakes, [3] wake IRQ fires, [4] other EE0 APIDs cleared,
// [5] last armcpu_sleep_register rc, [6] will-sleep notifies, [7] has-powered-on notifies,
// [8] pon_apid, [9] pdc_version, [10] spurious irqs, [11] last error
volatile int32_t j716f_sleep_stats[12] = {};

void j716f_sleep_probe(void);
void j716f_sleep_snapshot(char *out, size_t cap);
int j716f_sleep_now(void);
}

namespace {

constexpr IOOptionBits kWakeEventSource = 0x1; // kIOPMWakeEventSource
constexpr uint32_t kSpmiPolls = 100000u;

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

Window gCore, gCnfg, gObs, gChn, gIntr, gPdc;
uint32_t gApids = 0;
uint32_t gPdcVersion = 0;
int gPonApid = -1;
uint32_t gEe0OwnedMask[J716F_SLEEP_SPMI_MAX_APIDS / 32u] = {};
uint32_t gIdleStreak = 0;
volatile int gWakeSource = J716F_WAKE_NONE;
volatile uint32_t gIrqArmed = 0;
volatile uint32_t gSleepNowBusy = 0;
volatile uint32_t gSleepNowCalls = 0;
volatile int32_t gSleepNowLastRc = 0;

const uint32_t kWakeSpis[] = {J716F_SLEEP_POWER_INTID};

inline void dsbSy() {
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, size);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void failStage(int step, int err) {
    j716f_sleep_stats[11] = err;
    j716f_sleep_stats[0] = -step;
}

inline volatile uint32_t *obsReg(int apid) {
    return gObs.va + (j716f_sleep_spmi_v5_obs_off(static_cast<uint32_t>(apid), 0u) / 4u);
}

inline volatile uint32_t *chnlReg(int apid, uint32_t reg) {
    return gChn.va + (j716f_sleep_spmi_v5_chnl_off(static_cast<uint32_t>(apid), reg) / 4u);
}

inline bool isEe0Owned(int apid) {
    if (apid < 0 || static_cast<uint32_t>(apid) >= gApids) return false;
    return ((gEe0OwnedMask[static_cast<uint32_t>(apid) >> 5] >> (static_cast<uint32_t>(apid) & 31u)) & 1u) != 0u;
}

int spmiWait(volatile uint32_t *eng) {
    for (uint32_t i = 0; i < kSpmiPolls; ++i) {
        const uint32_t st = eng[0x08u / 4u];
        if (st & 1u) return (st & 0x0Eu) ? 2 : 0;
    }
    return 1;
}

int spmiRead8(int apid, uint8_t reg, uint8_t *out) {
    volatile uint32_t *obs = obsReg(apid);
    obs[0x00u / 4u] = (1u << 27) | (static_cast<uint32_t>(reg) << 4);
    const int rc = spmiWait(obs);
    if (rc) return rc;
    *out = static_cast<uint8_t>(obs[0x18u / 4u]);
    return 0;
}

int spmiWrite8(int apid, uint8_t reg, uint8_t val) {
    volatile uint32_t *ch = chnlReg(apid, 0u);
    ch[0x10u / 4u] = val;
    ch[0x00u / 4u] = static_cast<uint32_t>(reg) << 4;
    return spmiWait(ch);
}

void pdcSetPinEnabled(bool enable) {
    if (!gPdc.va) return;
    if (j716f_sleep_pdc_uses_bank_enable(gPdcVersion)) {
        gPdc.va[(J716F_SLEEP_PDC_IRQ_CFG + 4u * J716F_SLEEP_PDC_PIN) / 4u] =
            j716f_sleep_pdc_cfg_word(gPdcVersion, enable ? 1 : 0);
        volatile uint32_t *bank =
            &gPdc.va[(J716F_SLEEP_PDC_ENABLE_BANK + 4u * (J716F_SLEEP_PDC_PIN / 32u)) / 4u];
        const uint32_t bit = 1u << (J716F_SLEEP_PDC_PIN % 32u);
        if (enable) *bank = *bank | bit;
        else *bank = *bank & ~bit;
    } else {
        gPdc.va[(J716F_SLEEP_PDC_IRQ_CFG + 4u * J716F_SLEEP_PDC_PIN) / 4u] =
            j716f_sleep_pdc_cfg_word(gPdcVersion, enable ? 1 : 0);
    }
    dsbSy();
}

int armPonPowerIrq(int apid) {
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        uint8_t type = 0, high = 0, low = 0;
        int rc = spmiRead8(apid, J716F_SLEEP_PMIC_SET_TYPE, &type);
        unsigned step = 1u;
        if (!rc) { step = 2u; rc = spmiRead8(apid, J716F_SLEEP_PMIC_POL_HIGH, &high); }
        if (!rc) { step = 3u; rc = spmiRead8(apid, J716F_SLEEP_PMIC_POL_LOW, &low); }
        if (!rc) { step = 4u; rc = spmiWrite8(apid, J716F_SLEEP_PMIC_SET_TYPE, type | J716F_SLEEP_PON_POWER_BIT); }
        if (!rc) { step = 5u; rc = spmiWrite8(apid, J716F_SLEEP_PMIC_POL_HIGH, high | J716F_SLEEP_PON_POWER_BIT); }
        if (!rc) { step = 6u; rc = spmiWrite8(apid, J716F_SLEEP_PMIC_POL_LOW, low | J716F_SLEEP_PON_POWER_BIT); }
        if (!rc) { step = 7u; rc = spmiWrite8(apid, J716F_SLEEP_PMIC_LATCHED_CLR, J716F_SLEEP_PON_POWER_BIT); }
        if (!rc) { step = 8u; rc = spmiWrite8(apid, J716F_SLEEP_PMIC_EN_SET, J716F_SLEEP_PON_POWER_BIT); }
        if (!rc) {
            *chnlReg(apid, J716F_SLEEP_PIC_IRQ_CLEAR) = 0xFFu;
            *chnlReg(apid, J716F_SLEEP_PIC_ACC_ENABLE) = 1u;
            dsbSy();
            return 0;
        }
        if (attempt == 3u) return static_cast<int>((step << 2) | static_cast<unsigned>(rc));
        IOSleep(25);
    }
    return -1;
}

// Primary interrupt handler for GIC SPI 481 (SPMI periph_irq) while awake.
// Only touches APIDs verified as EE0-owned at boot; masks PDC pin if a spurious storm occurs.
void spmiWakeIrq(void *) {
    bool ours = false;
    for (uint32_t word = 0; word * 32u < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = static_cast<int>(word * 32u + static_cast<uint32_t>(__builtin_ctz(pending)));
            pending &= pending - 1u;
            if (!isEe0Owned(apid)) continue;
            if (apid != gPonApid) {
                *chnlReg(apid, J716F_SLEEP_PIC_IRQ_CLEAR) = 0xFFu;
                j716f_sleep_stats[4] = j716f_sleep_stats[4] + 1;
                continue;
            }
            const uint32_t st = *chnlReg(apid, J716F_SLEEP_PIC_IRQ_STATUS);
            *chnlReg(apid, J716F_SLEEP_PIC_IRQ_CLEAR) = st ? st : 0xFFu;
            if (st) (void)spmiWrite8(apid, J716F_SLEEP_PMIC_LATCHED_CLR, static_cast<uint8_t>(st));
            ours = true;
        }
    }
    dsbSy();
    if (!ours) {
        j716f_sleep_stats[10] = j716f_sleep_stats[10] + 1;
        if (j716f_sleep_storm_step(&gIdleStreak, 0, J716F_SLEEP_STORM_LIMIT)) {
            pdcSetPinEnabled(false);
            gIrqArmed = 0u;
            j716f_sleep_stats[0] = -9;
        }
        return;
    }
    (void)j716f_sleep_storm_step(&gIdleStreak, 1, J716F_SLEEP_STORM_LIMIT);
    j716f_sleep_stats[3] = j716f_sleep_stats[3] + 1;
}

// Runs on the boot core alone with interrupts masked just before entering WFI wait.
void sleepPrepare() {
    gWakeSource = J716F_WAKE_NONE;
    if (gIrqArmed && gPonApid >= 0) {
        // Clear any stale latched PON power-key edge from the press that initiated sleep.
        *chnlReg(gPonApid, J716F_SLEEP_PIC_IRQ_CLEAR) = 0xFFu;
        (void)spmiWrite8(gPonApid, J716F_SLEEP_PMIC_LATCHED_CLR, J716F_SLEEP_PON_POWER_BIT);
        *chnlReg(gPonApid, J716F_SLEEP_PIC_ACC_ENABLE) = 1u;
        dsbSy();
    }
    j716f_sleep_stats[1] = j716f_sleep_stats[1] + 1;
}

// Runs on the boot core alone with interrupts masked when a kept wake SPI fires in GIC.
int sleepShouldWake(uint32_t intid) {
    if (intid != J716F_SLEEP_POWER_INTID || !gIrqArmed || gPonApid < 0) return 0;
    int wake = 0;
    for (uint32_t word = 0; word * 32u < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = static_cast<int>(word * 32u + static_cast<uint32_t>(__builtin_ctz(pending)));
            pending &= pending - 1u;
            if (!isEe0Owned(apid)) continue;
            if (apid != gPonApid) {
                *chnlReg(apid, J716F_SLEEP_PIC_IRQ_CLEAR) = 0xFFu;
                j716f_sleep_stats[4] = j716f_sleep_stats[4] + 1;
                continue;
            }
            const uint32_t st = *chnlReg(apid, J716F_SLEEP_PIC_IRQ_STATUS);
            if (j716f_sleep_power_wakes(0u, st)) {
                wake = 1;
            } else {
                *chnlReg(apid, J716F_SLEEP_PIC_IRQ_CLEAR) = st ? st : 0xFFu;
                if (st) (void)spmiWrite8(apid, J716F_SLEEP_PMIC_LATCHED_CLR, static_cast<uint8_t>(st));
            }
        }
    }
    if (!wake) {
        uint8_t rt = 0;
        if (!spmiRead8(gPonApid, J716F_SLEEP_PMIC_RT_STS, &rt) && j716f_sleep_power_wakes(rt, 0u)) {
            wake = 1;
        }
    }
    dsbSy();
    if (wake) {
        gWakeSource = J716F_WAKE_POWER;
        if (&j716f_buttons_swallow_power_wake) j716f_buttons_swallow_power_wake();
        return 1;
    }
    return 0;
}

void sleepRestore() {
    if (gWakeSource == J716F_WAKE_POWER) {
        j716f_sleep_stats[2] = j716f_sleep_stats[2] + 1;
    }
}

const armcpu_sleep_board gBoard = {
    sleepPrepare,
    sleepShouldWake,
    sleepRestore,
    kWakeSpis,
    sizeof(kWakeSpis) / sizeof(kWakeSpis[0]),
    nullptr,
    0u,
};

uint64_t counterMs(uint64_t ticks) {
    uint64_t hz = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? ticks / (hz / 1000ULL) : 0ULL;
}

IOReturn sleepWakeInterest(void *, void *, natural_t message, IOService *, void *, vm_size_t) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    switch (message) {
    case kIOMessageSystemWillSleep:
        j716f_sleep_stats[6] = j716f_sleep_stats[6] + 1;
        IOLog("[J716F sleep] entering sleep: power_key_armed=%u pon_apid=%d intid=%u\n",
              gIrqArmed, gPonApid, J716F_SLEEP_POWER_INTID);
        break;
    case kIOMessageSystemWillPowerOn:
        if (root && gWakeSource == J716F_WAKE_POWER) {
            root->claimSystemWakeEvent(root, kWakeEventSource, "j716f power key");
        }
        break;
    case kIOMessageSystemHasPoweredOn: {
        j716f_sleep_stats[7] = j716f_sleep_stats[7] + 1;
        if (&armcpu_sleep_stats) {
            const volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
            IOLog("[J716F sleep] woke by %s (intid=%u) after %llu ms; entries=%u spurious=%u masked=%u ticks=%u unarmed=%u cpu_off_fail=%u phase=%u\n",
                  j716f_sleep_woke_by(st.last_reason, gWakeSource),
                  st.last_intid,
                  static_cast<unsigned long long>(counterMs(st.asleep_ticks)),
                  st.entries, st.spurious, st.masked, st.ticks, st.unarmed,
                  st.cpu_off_failures, st.phase);
        }
        if (root && gWakeSource == J716F_WAKE_POWER) {
            root->requestUserActive(root, "j716f power key");
        }
        break;
    }
    default:
        break;
    }
    return kIOReturnSuccess;
}

bool setupHardware() {
    if (!mapWindow(gCore, J716F_SLEEP_SPMI_CORE_BASE, 0x2000u) ||
        !mapWindow(gCnfg, J716F_SLEEP_SPMI_CNFG_BASE, 0x2000u) ||
        !mapWindow(gIntr, J716F_SLEEP_SPMI_INTR_BASE, 0x1000u) ||
        !mapWindow(gPdc, J716F_SLEEP_PDC_BASE, 0x2000u)) {
        failStage(2, -12);
        return false;
    }
    const uint32_t ver = gCore.va[0];
    gApids = gCore.va[1] & 0x7FFu;
    if (!j716f_sleep_spmi_v5_version_ok(ver, gApids)) {
        failStage(3, static_cast<int>(ver));
        return false;
    }
    const uint64_t obsBytes = ((J716F_SLEEP_SPMI_OBS_STRIDE * gApids) + 0xFFFULL) & ~0xFFFULL;
    const uint64_t chnBytes = J716F_SLEEP_SPMI_CHNL_STRIDE * gApids;
    if (!mapWindow(gObs, J716F_SLEEP_SPMI_OBSRVR_BASE, obsBytes) ||
        !mapWindow(gChn, J716F_SLEEP_SPMI_CHNLS_BASE, chnBytes)) {
        failStage(4, -12);
        return false;
    }

    int ponApid = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        const uint32_t owner = gCnfg.va[(J716F_SLEEP_SPMI_CNFG_OWN_OFF + 4u * i) / 4u] & 7u;
        if (owner == 0u) {
            gEe0OwnedMask[i >> 5] |= (1u << (i & 31u));
        }
        const uint32_t m = gCore.va[(J716F_SLEEP_SPMI_APID_MAP_OFF + 4u * i) / 4u];
        if (!m || ((m >> 8) & 0xFFFu) != J716F_SLEEP_PON_PPID) continue;
        const bool irqOwner = ((m >> 24) & 1u) != 0u;
        if (owner == 0u && (ponApid < 0 || irqOwner)) {
            ponApid = static_cast<int>(i);
        }
    }
    gPonApid = ponApid;
    j716f_sleep_stats[8] = gPonApid;
    if (gPonApid < 0) {
        failStage(5, -2);
        return false;
    }

    int rc = armPonPowerIrq(gPonApid);
    if (rc) {
        failStage(6, rc);
        return false;
    }

    gPdcVersion = gPdc.va[J716F_SLEEP_PDC_VERSION_OFF / 4u];
    j716f_sleep_stats[9] = static_cast<int32_t>(gPdcVersion);
    pdcSetPinEnabled(true);

    if (!armcpu_spi_attach) {
        failStage(7, -78);
        return false;
    }
    for (unsigned tries = 0; ; ++tries) {
        rc = armcpu_spi_attach(J716F_SLEEP_POWER_INTID, false, spmiWakeIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries >= 240u) break;
        IOSleep(250);
    }
    if (rc) {
        pdcSetPinEnabled(false);
        failStage(7, rc);
        return false;
    }
    gIrqArmed = 1u;
    return true;
}

void sleepSetupThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "j716f sleep");
    if (!setupHardware()) {
        IOLog("[J716F sleep] hardware setup failed stage=%d err=%d pon_apid=%d pdc=0x%x\n",
              j716f_sleep_stats[0], j716f_sleep_stats[11], gPonApid, gPdcVersion);
        return;
    }

    int rc = -1;
    for (unsigned tries = 0; tries <= 240u; ++tries) {
        rc = armcpu_sleep_register(&gBoard);
        if (rc == 0) break;
        IOSleep(250);
    }
    j716f_sleep_stats[5] = rc;
    if (rc != 0) {
        failStage(8, rc);
        IOLog("[J716F sleep] armcpu_sleep_register failed rc=%d\n", rc);
        return;
    }

    IONotifier *notifier = nullptr;
    for (unsigned tries = 0; tries <= 240u && !notifier; ++tries) {
        if (IOService::getPMRootDomain()) {
            notifier = registerSleepWakeInterest(sleepWakeInterest, nullptr, nullptr);
        }
        if (!notifier) IOSleep(250);
    }
    if (!notifier) {
        IOLog("[J716F sleep] warning: sleep/wake interest unavailable (ArmCpu sleep still registered)\n");
    }

    j716f_sleep_stats[0] = 2;
    IOLog("[J716F sleep] armed power wake intid=%u (SPI %u, PDC pin %u v0x%x, PON apid=%d, notifier=%d)\n",
          J716F_SLEEP_POWER_INTID, J716F_SLEEP_POWER_SPI, J716F_SLEEP_PDC_PIN,
          gPdcVersion, gPonApid, notifier != nullptr);
}

void sleepNowThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "j716f sleep now");
    IOSleep(1000);
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root) {
        gSleepNowLastRc = kIOReturnNotReady;
        IOLog("[J716F sleep] sleep.now aborted: no PMRootDomain\n");
    } else {
        const uint32_t cpuAst = static_cast<uint32_t>(root->getPMAssertionLevel(kIOPMDriverAssertionCPUBit));
        const uint32_t sup = static_cast<uint32_t>(root->getSleepSupported());
        IOLog("[J716F sleep] sleep.now invoking IOPMrootDomain::sleepSystem() (sup=0x%x cpu_ast=%u)\n",
              sup, cpuAst);
        const IOReturn rc = root->sleepSystem();
        gSleepNowLastRc = static_cast<int32_t>(rc);
        IOLog("[J716F sleep] sleep.now sleepSystem() -> 0x%x\n", static_cast<unsigned>(rc));
    }
    __atomic_store_n(&gSleepNowBusy, 0u, __ATOMIC_RELEASE);
}

} // namespace

extern "C" void j716f_sleep_probe(void) {
    unsigned enabled = 0u;
    if (!PE_parse_boot_argn("platform-sleep", &enabled, sizeof(enabled)) || enabled != 1u) {
        return;
    }
    if (j716f_sleep_stats[0] != 0) return;
    j716f_sleep_stats[0] = 1;
    if (!armcpu_sleep_register) {
        failStage(1, -78);
        IOLog("[J716F sleep] armcpu_sleep_register missing\n");
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(sleepSetupThread, nullptr, &thread) == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    } else {
        failStage(1, -12);
    }
}

extern "C" int j716f_sleep_now(void) {
    if (j716f_sleep_stats[0] != 2) return -1;
    if (!IOService::getPMRootDomain()) return -2;
    if (__atomic_exchange_n(&gSleepNowBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return -3;
    __atomic_fetch_add(&gSleepNowCalls, 1u, __ATOMIC_RELAXED);
    thread_t thread = nullptr;
    if (kernel_thread_start(sleepNowThread, nullptr, &thread) == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
        return 0;
    }
    __atomic_store_n(&gSleepNowBusy, 0u, __ATOMIC_RELEASE);
    return -4;
}

extern "C" void j716f_sleep_snapshot(char *out, size_t cap) {
    if (!out || !cap) return;
    uint32_t pmSup = 0u, pmCpuAst = 0u;
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        pmSup = static_cast<uint32_t>(root->getSleepSupported());
        pmCpuAst = static_cast<uint32_t>(root->getPMAssertionLevel(kIOPMDriverAssertionCPUBit));
    }
    if (&armcpu_sleep_stats) {
        const volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
        snprintf(out, cap,
                 "[usb] SLEEP: stage=%d armed=%u pon=%d pdc=0x%x irq=%d clr=%d spur=%d err=%d reg=%d pm=%d/%d pmrd=(sup=0x%x cpu_ast=%u now=%u/0x%x) | "
                 "armcpu: phase=%u entries=%u woke=%s(intid=%u) asleep_ms=%llu spur=%u masked=%u ticks=%u unarmed=%u off_fail=%u\r\n",
                 j716f_sleep_stats[0], gIrqArmed, j716f_sleep_stats[8],
                 static_cast<unsigned>(j716f_sleep_stats[9]),
                 j716f_sleep_stats[3], j716f_sleep_stats[4], j716f_sleep_stats[10],
                 j716f_sleep_stats[11], j716f_sleep_stats[5],
                 j716f_sleep_stats[6], j716f_sleep_stats[7],
                 pmSup, pmCpuAst, gSleepNowCalls, static_cast<unsigned>(gSleepNowLastRc),
                 st.phase, st.entries, j716f_sleep_woke_by(st.last_reason, gWakeSource),
                 st.last_intid, static_cast<unsigned long long>(counterMs(st.asleep_ticks)),
                 st.spurious, st.masked, st.ticks, st.unarmed, st.cpu_off_failures);
    } else {
        snprintf(out, cap,
                 "[usb] SLEEP: stage=%d armed=%u pon=%d pdc=0x%x irq=%d clr=%d spur=%d err=%d reg=%d pm=%d/%d pmrd=(sup=0x%x cpu_ast=%u now=%u/0x%x) (armcpu_sleep_stats unavailable)\r\n",
                 j716f_sleep_stats[0], gIrqArmed, j716f_sleep_stats[8],
                 static_cast<unsigned>(j716f_sleep_stats[9]),
                 j716f_sleep_stats[3], j716f_sleep_stats[4], j716f_sleep_stats[10],
                 j716f_sleep_stats[11], j716f_sleep_stats[5],
                 j716f_sleep_stats[6], j716f_sleep_stats[7],
                 pmSup, pmCpuAst, gSleepNowCalls, static_cast<unsigned>(gSleepNowLastRc));
    }
}
