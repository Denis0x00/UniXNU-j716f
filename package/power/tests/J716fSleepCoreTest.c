/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit test for package/power/J716fSleepCore.h (ArmCpu PR #7 wake-source core). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../J716fSleepCore.h"

struct test_armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    void (*tick)(void);
    uint32_t tick_s;
};

struct test_armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};

int main(void) {
    /* 1. ArmCpu PR #7 ABI struct sizes */
    assert(sizeof(struct test_armcpu_sleep_board) == J716F_SLEEP_ARMCPU_BOARD_SIZE);
    assert(sizeof(struct test_armcpu_sleep_stats) == J716F_SLEEP_ARMCPU_STATS_SIZE);

    /* 2. SM8250 SPMI v5 address math & version validation */
    assert(J716F_SLEEP_POWER_INTID == 513u);
    assert(j716f_sleep_spmi_v5_chnl_off(0u, J716F_SLEEP_PIC_ACC_ENABLE) == 0x0100ULL);
    assert(j716f_sleep_spmi_v5_chnl_off(12u, J716F_SLEEP_PIC_IRQ_STATUS) == 0xC0104ULL);
    assert(j716f_sleep_spmi_v5_chnl_off(511u, J716F_SLEEP_PIC_IRQ_CLEAR) == 0x1FF0108ULL);
    assert(j716f_sleep_spmi_v5_obs_off(12u, 0x18u) == 0x618ULL);

    assert(j716f_sleep_spmi_v5_version_ok(0x50000000u, 512u));
    assert(j716f_sleep_spmi_v5_version_ok(0x50010000u, 256u));
    assert(!j716f_sleep_spmi_v5_version_ok(0x70000000u, 512u)); /* v7 rejected */
    assert(!j716f_sleep_spmi_v5_version_ok(0x20000000u, 512u)); /* v2 rejected */
    assert(!j716f_sleep_spmi_v5_version_ok(0x50000000u, 0u));
    assert(!j716f_sleep_spmi_v5_version_ok(0x50000000u, 513u));

    /* 3. PDC v2.x (SM8250 kona) vs v3.2+ configuration words */
    assert(j716f_sleep_pdc_uses_bank_enable(0x00020100u) == 1);
    assert(j716f_sleep_pdc_cfg_word(0x00020100u, 1) == 4u);
    assert(j716f_sleep_pdc_cfg_word(0x00020100u, 0) == 4u);
    assert(j716f_sleep_pdc_uses_bank_enable(0x00030200u) == 0);
    assert(j716f_sleep_pdc_cfg_word(0x00030200u, 1) == ((1u << 3) | 4u));
    assert(j716f_sleep_pdc_cfg_word(0x00030200u, 0) == 4u);

    /* 4. PM8150 PON Power key wake check (KPDPWR_N = bit 0, RESIN_N = bit 1 ignored) */
    assert(!j716f_sleep_power_wakes(0x00u, 0x00u));
    assert(!j716f_sleep_power_wakes(J716F_SLEEP_PON_RESIN_BIT, 0x00u));
    assert(!j716f_sleep_power_wakes(0x00u, J716F_SLEEP_PON_RESIN_BIT));
    assert(j716f_sleep_power_wakes(J716F_SLEEP_PON_POWER_BIT, 0x00u));
    assert(j716f_sleep_power_wakes(0x00u, J716F_SLEEP_PON_POWER_BIT));
    assert(j716f_sleep_power_wakes(J716F_SLEEP_PON_POWER_BIT, J716F_SLEEP_PON_POWER_BIT));

    /* 5. Wake-press swallow state machine */
    int swallow = 0;
    assert(j716f_sleep_swallow(&swallow, 1) == 1);
    assert(j716f_sleep_swallow(&swallow, 0) == 0);
    swallow = 1;
    assert(j716f_sleep_swallow(&swallow, 1) == 0 && swallow == 1);
    assert(j716f_sleep_swallow(&swallow, 1) == 0 && swallow == 1);
    assert(j716f_sleep_swallow(&swallow, 0) == 0 && swallow == 0);
    assert(j716f_sleep_swallow(&swallow, 1) == 1 && swallow == 0);

    /* 6. Spurious interrupt storm guard */
    uint32_t streak = 0u;
    for (uint32_t i = 0; i < 999u; ++i) {
        assert(j716f_sleep_storm_step(&streak, 0, J716F_SLEEP_STORM_LIMIT) == 0);
    }
    assert(streak == 999u);
    assert(j716f_sleep_storm_step(&streak, 1, J716F_SLEEP_STORM_LIMIT) == 0);
    assert(streak == 0u);
    for (uint32_t i = 0; i < 999u; ++i) {
        assert(j716f_sleep_storm_step(&streak, 0, J716F_SLEEP_STORM_LIMIT) == 0);
    }
    assert(j716f_sleep_storm_step(&streak, 0, J716F_SLEEP_STORM_LIMIT) == 1);

    /* 7. Wake reason formatting */
    assert(strcmp(j716f_sleep_woke_by(J716F_SLEEP_REASON_SOURCE, J716F_WAKE_POWER), "power") == 0);
    assert(strcmp(j716f_sleep_woke_by(J716F_SLEEP_REASON_TIMER, J716F_WAKE_NONE), "timer") == 0);
    assert(strcmp(j716f_sleep_woke_by(J716F_SLEEP_REASON_STORM, J716F_WAKE_NONE), "storm") == 0);
    assert(strcmp(j716f_sleep_woke_by(0u, J716F_WAKE_NONE), "nothing") == 0);

    printf("J716fSleepCoreTest: ALL PASSED\n");
    return 0;
}
