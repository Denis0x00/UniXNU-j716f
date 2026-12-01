/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB-J716F (SM8250 / PM8150) platform sleep wake-source logic for ArmCpu PR #7
 * (drivers/ArmCpu/ArmCpuSleep.h, boot-arg platform-sleep=1).
 *
 * Verified against TB-J716F stock DTB (qcom,spmi@c440000 + interrupt-controller@b220000):
 *   - SPMI arbiter v5:
 *       core   0x0C440000 (0x1100), APID_MAP at +0x900 + 4*apid
 *       chnls  0x0C600000 (0x2000000), stride 0x10000 per APID
 *       obsrvr 0x0E600000 (0x100000), stride 0x80 per APID (EE 0)
 *       intr   0x0E700000 (0xA0000), EE 0 accumulated status words at +4*word
 *       cnfg   0x0C40A000 (0x26000), owner table at +0x700 + 4*apid
 *   - PM8150 PON (SID 0, peripheral 0x08 -> PPID 0x008):
 *       KPDPWR_N (Power key) is interrupt bit 0 (0x01) in RT_STS / PIC_IRQ_STATUS.
 *   - PDC (qcom,kona-pdc @ 0x0B220000):
 *       SPMI periph_irq -> PDC pin 1 (level high) -> GIC SPI 481 (0x1e0 + 1) -> INTID 513 (32 + 481).
 *
 * Host-tested under ASan/UBSan by package/power/tests/J716fSleepCoreTest.c.
 */
#ifndef J716F_SLEEP_CORE_H
#define J716F_SLEEP_CORE_H

#include <stdint.h>

#define J716F_SLEEP_SPMI_CORE_BASE     0x0C440000ULL
#define J716F_SLEEP_SPMI_CHNLS_BASE    0x0C600000ULL
#define J716F_SLEEP_SPMI_OBSRVR_BASE   0x0E600000ULL
#define J716F_SLEEP_SPMI_INTR_BASE     0x0E700000ULL
#define J716F_SLEEP_SPMI_CNFG_BASE     0x0C40A000ULL
#define J716F_SLEEP_PDC_BASE           0x0B220000ULL

#define J716F_SLEEP_SPMI_APID_MAP_OFF  0x0900u
#define J716F_SLEEP_SPMI_CNFG_OWN_OFF  0x0700u
#define J716F_SLEEP_SPMI_MAX_APIDS     512u
#define J716F_SLEEP_SPMI_OBS_STRIDE    0x0080ULL
#define J716F_SLEEP_SPMI_CHNL_STRIDE   0x10000ULL

/* SPMI v5 per-APID PIC registers inside chnls + 0x10000 * apid */
#define J716F_SLEEP_PIC_ACC_ENABLE     0x0100u
#define J716F_SLEEP_PIC_IRQ_STATUS     0x0104u
#define J716F_SLEEP_PIC_IRQ_CLEAR      0x0108u

/* PM8150 PON peripheral interrupt registers */
#define J716F_SLEEP_PON_PPID           0x008u
#define J716F_SLEEP_PON_POWER_BIT      0x01u /* KPDPWR_N */
#define J716F_SLEEP_PON_RESIN_BIT      0x02u /* RESIN_N (VolDown) */
#define J716F_SLEEP_PMIC_RT_STS        0x10u
#define J716F_SLEEP_PMIC_SET_TYPE      0x11u
#define J716F_SLEEP_PMIC_POL_HIGH      0x12u
#define J716F_SLEEP_PMIC_POL_LOW       0x13u
#define J716F_SLEEP_PMIC_LATCHED_CLR   0x14u
#define J716F_SLEEP_PMIC_EN_SET        0x15u

/* PDC (qcom,kona-pdc) + GIC SPI */
#define J716F_SLEEP_PDC_PIN            1u
#define J716F_SLEEP_POWER_SPI          481u
#define J716F_SLEEP_POWER_INTID        (32u + J716F_SLEEP_POWER_SPI)
#define J716F_SLEEP_PDC_VERSION_OFF    0x1000u
#define J716F_SLEEP_PDC_ENABLE_BANK    0x0010u
#define J716F_SLEEP_PDC_IRQ_CFG        0x0110u
#define J716F_SLEEP_PDC_V32            0x00030200u
#define J716F_SLEEP_PDC_LEVEL_HIGH     4u
#define J716F_SLEEP_PDC_V32_ENABLE     (1u << 3)

/* Matches drivers/ArmCpu/ArmCpuSleep.h ABI sizes and reason codes */
#define J716F_SLEEP_ARMCPU_BOARD_SIZE  56u
#define J716F_SLEEP_ARMCPU_STATS_SIZE  48u
#define J716F_SLEEP_REASON_SOURCE      1u
#define J716F_SLEEP_REASON_TIMER       2u
#define J716F_SLEEP_REASON_STORM       3u

#define J716F_SLEEP_STORM_LIMIT        1000u

enum j716f_wake_source {
    J716F_WAKE_NONE  = 0,
    J716F_WAKE_POWER = 1,
};

static inline uint64_t j716f_sleep_spmi_v5_chnl_off(uint32_t apid, uint32_t reg) {
    return ((uint64_t)apid * J716F_SLEEP_SPMI_CHNL_STRIDE) + (uint64_t)reg;
}

static inline uint64_t j716f_sleep_spmi_v5_obs_off(uint32_t apid, uint32_t reg) {
    return ((uint64_t)apid * J716F_SLEEP_SPMI_OBS_STRIDE) + (uint64_t)reg;
}

static inline int j716f_sleep_spmi_v5_version_ok(uint32_t version, uint32_t apids) {
    return version >= 0x50000000u && version < 0x70000000u &&
           apids > 0u && apids <= J716F_SLEEP_SPMI_MAX_APIDS;
}

static inline int j716f_sleep_pdc_uses_bank_enable(uint32_t pdc_version) {
    return pdc_version < J716F_SLEEP_PDC_V32;
}

static inline uint32_t j716f_sleep_pdc_cfg_word(uint32_t pdc_version, int enable) {
    if (!j716f_sleep_pdc_uses_bank_enable(pdc_version) && enable) {
        return J716F_SLEEP_PDC_V32_ENABLE | J716F_SLEEP_PDC_LEVEL_HIGH;
    }
    return J716F_SLEEP_PDC_LEVEL_HIGH;
}

static inline int j716f_sleep_power_wakes(uint8_t pon_rt_sts, uint32_t pon_irq_status) {
    return (((uint32_t)pon_rt_sts | pon_irq_status) & J716F_SLEEP_PON_POWER_BIT) != 0u;
}

/* Suppresses the Power key press that woke the device and its matching release;
 * the first observation of a released key clears *pending. */
static inline int j716f_sleep_swallow(int *pending, int pressed) {
    if (!pending || !*pending) return pressed ? 1 : 0;
    if (!pressed) *pending = 0;
    return 0;
}

/* Tracks consecutive spurious interrupts without a matching owned source; returns 1
 * once the streak hits limit so the caller masks the PDC line to prevent a live lock. */
static inline int j716f_sleep_storm_step(uint32_t *idle_streak, int ours, uint32_t limit) {
    if (!idle_streak) return 0;
    if (ours) {
        *idle_streak = 0u;
        return 0;
    }
    if (*idle_streak < limit) {
        *idle_streak = *idle_streak + 1u;
    }
    return (*idle_streak >= limit) ? 1 : 0;
}

static inline const char *j716f_sleep_woke_by(uint32_t armcpu_reason, int source) {
    if (source == J716F_WAKE_POWER) return "power";
    if (armcpu_reason == J716F_SLEEP_REASON_TIMER) return "timer";
    if (armcpu_reason == J716F_SLEEP_REASON_STORM) return "storm";
    return "nothing";
}

#endif /* J716F_SLEEP_CORE_H */
