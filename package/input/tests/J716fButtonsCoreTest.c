// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for J716fButtonsCore.h (debounce + Power long-press shutdown chord).
#include <assert.h>
#include <stdio.h>
#include "J716fButtonsCore.h"

static void test_buttons_mask_and_debounce(void) {
    // GPIO6 is active low: bit 0 == 1 means VolUp released, bit 0 == 0 means VolUp pressed.
    assert(buttons_mask(0x00u, 0x01u) == 0u);
    assert(buttons_mask(BTN_PON_KPDPWR, 0x01u) == BTN_POWER);
    assert(buttons_mask(BTN_PON_RESIN, 0x01u) == BTN_VOLUME_DOWN);
    assert(buttons_mask(0x00u, 0x00u) == BTN_VOLUME_UP);
    assert(buttons_mask(BTN_PON_KPDPWR | BTN_PON_RESIN, 0x00u) ==
           (BTN_POWER | BTN_VOLUME_UP | BTN_VOLUME_DOWN));

    struct buttons_debounce d = {0, 0, 0};
    assert(buttons_debounce_step(&d, BTN_POWER, 2u) == 0);
    assert(d.stable == 0u);
    assert(buttons_debounce_step(&d, BTN_POWER, 2u) == 1);
    assert(d.stable == BTN_POWER);
    assert(buttons_debounce_step(&d, 0u, 2u) == 0);
    assert(buttons_debounce_step(&d, 0u, 2u) == 1);
    assert(d.stable == 0u);
}

static void test_short_power_tap(void) {
    struct buttons_power_hold s = {BTN_PH_IDLE, 0u, 0u};
    // Press Power for 150 ms (15 ticks < 45 ticks), then release -> clean 150 ms BTN_POWER tap.
    for (unsigned i = 0; i < 15u; ++i) {
        assert(buttons_power_hold_step(&s, BTN_POWER, 1) == 0u);
    }
    assert(s.state == BTN_PH_PENDING);

    unsigned pulse_ticks = 0u;
    for (unsigned i = 0; i < 24u; ++i) {
        uint32_t out = buttons_power_hold_step(&s, 0u, 1);
        if (out == BTN_POWER) {
            ++pulse_ticks;
        } else {
            assert(out == 0u);
        }
    }
    assert(pulse_ticks == BTN_POWER_TAP_PULSE_TICKS);
    assert(s.state == BTN_PH_IDLE);
    assert(s.chord_triggers == 0u);
}

static void test_long_power_hold_full(void) {
    struct buttons_power_hold s = {BTN_PH_IDLE, 0u, 0u};
    // Hold Power alone for 44 ticks (440 ms): still pending, output 0.
    for (unsigned i = 0; i < BTN_POWER_HOLD_TICKS - 1u; ++i) {
        assert(buttons_power_hold_step(&s, BTN_POWER, 1) == 0u);
    }
    assert(s.state == BTN_PH_PENDING);

    // Tick 45 (450 ms): transitions directly to simultaneous BTN_POWER | BTN_VOLUME_UP.
    assert(buttons_power_hold_step(&s, BTN_POWER, 1) == (BTN_POWER | BTN_VOLUME_UP));
    assert(s.state == BTN_PH_CHORD_HOLD);
    assert(s.chord_triggers == 1u);

    // Keep holding for 220 more ticks (well past minimum 170 ticks).
    for (unsigned i = 0; i < 220u; ++i) {
        assert(buttons_power_hold_step(&s, BTN_POWER, 1) == (BTN_POWER | BTN_VOLUME_UP));
    }

    // Release physical Power -> immediately releases chord.
    assert(buttons_power_hold_step(&s, 0u, 1) == 0u);
    assert(s.state == BTN_PH_IDLE);
}

static void test_long_power_early_release_completes_min_hold(void) {
    struct buttons_power_hold s = {BTN_PH_IDLE, 0u, 0u};
    for (unsigned i = 0; i < BTN_POWER_HOLD_TICKS - 1u; ++i) {
        assert(buttons_power_hold_step(&s, BTN_POWER, 1) == 0u);
    }
    assert(buttons_power_hold_step(&s, BTN_POWER, 1) == (BTN_POWER | BTN_VOLUME_UP));
    assert(s.chord_triggers == 1u);

    // User releases Power after only 20 ticks of chord hold: must keep asserting until MIN_TICKS
    // so SpringBoard opens Slide to Power Off instead of taking an accidental screenshot.
    unsigned held = 1u;
    for (unsigned i = 0; i < 20u; ++i) {
        assert(buttons_power_hold_step(&s, BTN_POWER, 1) == (BTN_POWER | BTN_VOLUME_UP));
        ++held;
    }
    while (held < BTN_POWER_CHORD_MIN_TICKS) {
        assert(buttons_power_hold_step(&s, 0u, 1) == (BTN_POWER | BTN_VOLUME_UP));
        ++held;
    }
    assert(buttons_power_hold_step(&s, 0u, 1) == 0u);
    assert(s.state == BTN_PH_IDLE);
}

static void test_physical_chords_and_volume_passthrough(void) {
    struct buttons_power_hold s = {BTN_PH_IDLE, 0u, 0u};
    // Standalone volume buttons pass through with zero latency.
    assert(buttons_power_hold_step(&s, BTN_VOLUME_UP, 1) == BTN_VOLUME_UP);
    assert(buttons_power_hold_step(&s, 0u, 1) == 0u);
    assert(buttons_power_hold_step(&s, BTN_VOLUME_DOWN, 1) == BTN_VOLUME_DOWN);
    assert(buttons_power_hold_step(&s, 0u, 1) == 0u);

    // Physical Power+VolUp screenshot: Power arrives 30 ms before VolUp, then both released quickly.
    assert(buttons_power_hold_step(&s, BTN_POWER, 1) == 0u);
    assert(buttons_power_hold_step(&s, BTN_POWER, 1) == 0u);
    assert(buttons_power_hold_step(&s, BTN_POWER | BTN_VOLUME_UP, 1) == (BTN_POWER | BTN_VOLUME_UP));
    assert(s.state == BTN_PH_IDLE);
    assert(buttons_power_hold_step(&s, 0u, 1) == 0u);
    assert(s.chord_triggers == 0u);

    // Disabled switch passes raw BTN_POWER through immediately.
    assert(buttons_power_hold_step(&s, BTN_POWER, 0) == BTN_POWER);
    assert(buttons_power_hold_step(&s, 0u, 0) == 0u);
}

int main(void) {
    test_buttons_mask_and_debounce();
    test_short_power_tap();
    test_long_power_hold_full();
    test_long_power_early_release_completes_min_hold();
    test_physical_chords_and_volume_passthrough();
    printf("J716fButtonsCoreTest: PASS\n");
    return 0;
}
