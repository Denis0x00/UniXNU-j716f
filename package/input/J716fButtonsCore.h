// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F hardware keys, debounce, and Power long-press shutdown chord state machine.
// Sources: stock TB-J716F DTB (PM8150 PON + GPIO6) and Linux pm8941-pwrkey.c / pinctrl-spmi-gpio.c.
//   power       PM8150 (SID 0) PON at 0x800, pon-type 0 "kpdpwr" (KEY_POWER): PON_RT_STS 0x810 bit 0, set while pressed
//   volume down the same PON, pon-type 1 "resin" (KEY_VOLUMEDOWN): PON_RT_STS bit 1, set while pressed
//   volume up   gpio_keys vol_up = PM8150 GPIO6 (pinctrl@c000, peripheral 0xc5), active low with a pull-up:
//               its RT_STS 0xc510 bit 0 is the input level, 0 while pressed
// The mask is NativeHidInput's report 2 (Consumer): bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement.
#ifndef PIPA_BUTTONS_CORE_H
#define PIPA_BUTTONS_CORE_H
#include <stdint.h>

#define BTN_PON_PPID 0x008u
#define BTN_GPIO6_PPID 0x0c5u
#define BTN_RT_STS 0x10u
#define BTN_PON_KPDPWR (1u << 0)
#define BTN_PON_RESIN (1u << 1)
#define BTN_GPIO_IN (1u << 0)
// PMIC GPIO configuration registers (pinctrl-spmi-gpio.c), logged once to show whether the firmware left GPIO6 an input.
#define BTN_GPIO_TYPE 0x04u                // 0x10 = GPIO
#define BTN_GPIO_SUBTYPE 0x05u
#define BTN_GPIO_MODE_CTL 0x40u            // bits 6:4 (LV/MV) mode, 0 = digital input
#define BTN_GPIO_DIG_PULL 0x42u            // 0 = 30 uA pull-up
#define BTN_GPIO_EN_CTL 0x46u              // bit 7 enable

#define BTN_POWER (1u << 1)
#define BTN_VOLUME_UP (1u << 2)
#define BTN_VOLUME_DOWN (1u << 3)

// At 10 ms polling cadence:
//   < 450 ms single Power press -> clean 150 ms BTN_POWER tap (lock/wake).
//   >= 450 ms single Power hold -> simultaneous BTN_POWER | BTN_VOLUME_UP chord held for at least
//   1700 ms so all-screen iPadOS 17 (home-button-type=2, LockVolumeButtons-Shutdown) opens
//   "Slide to Power Off" cleanly instead of invoking disabled Siri or taking an accidental screenshot.
#define BTN_POWER_HOLD_TICKS 45u
#define BTN_POWER_TAP_PULSE_TICKS 15u
#define BTN_POWER_CHORD_MIN_TICKS 170u

enum buttons_power_hold_state {
    BTN_PH_IDLE = 0,
    BTN_PH_PENDING = 1,
    BTN_PH_TAP_PULSE = 2,
    BTN_PH_CHORD_HOLD = 3,
};

struct buttons_power_hold {
    uint8_t state;
    uint32_t ticks;
    uint32_t chord_triggers;
};

static inline uint32_t buttons_mask(uint8_t pon_rt_sts, uint8_t gpio6_rt_sts) {
    return ((pon_rt_sts & BTN_PON_KPDPWR) ? BTN_POWER : 0) | ((pon_rt_sts & BTN_PON_RESIN) ? BTN_VOLUME_DOWN : 0) |
           ((gpio6_rt_sts & BTN_GPIO_IN) ? 0 : BTN_VOLUME_UP);
}

// A new mask counts once it has been read the same `samples` times in a row (the DT's debounce: 15 ms for volume up; the PON
// debounces its own keys in hardware). Returns 1 when the stable mask changed.
struct buttons_debounce {uint32_t stable, candidate; unsigned seen;};
static inline int buttons_debounce_step(struct buttons_debounce *d, uint32_t mask, unsigned samples) {
    if (mask != d->candidate) {d->candidate = mask; d->seen = 1;}
    else if (d->seen < samples) ++d->seen;
    if (d->seen >= samples && d->candidate != d->stable) {d->stable = d->candidate; return 1;}
    return 0;
}

// Translates a single-button Power long-press on home-button-type=2 iPadOS into a simultaneous
// Power+VolUp shutdown chord while keeping short Power taps, physical Power+VolUp screenshots,
// physical Power+VolDown chords, and standalone Volume presses intact.
static inline uint32_t buttons_power_hold_step(struct buttons_power_hold *s, uint32_t phys_mask, int enabled) {
    if (!enabled) {
        s->state = BTN_PH_IDLE;
        s->ticks = 0u;
        return phys_mask;
    }

    switch (s->state) {
    case BTN_PH_IDLE:
        if (phys_mask == BTN_POWER) {
            s->state = BTN_PH_PENDING;
            s->ticks = 1u;
            return 0u;
        }
        return phys_mask;

    case BTN_PH_PENDING:
        if (phys_mask == 0u) {
            s->state = BTN_PH_TAP_PULSE;
            s->ticks = BTN_POWER_TAP_PULSE_TICKS;
            return BTN_POWER;
        }
        if (phys_mask != BTN_POWER) {
            // Physical chord (e.g. Power+VolUp screenshot/shutdown) or volume press: pass through immediately.
            s->state = BTN_PH_IDLE;
            s->ticks = 0u;
            return phys_mask;
        }
        if (s->ticks < BTN_POWER_HOLD_TICKS) {
            ++s->ticks;
        }
        if (s->ticks >= BTN_POWER_HOLD_TICKS) {
            s->state = BTN_PH_CHORD_HOLD;
            s->ticks = 1u;
            ++s->chord_triggers;
            return BTN_POWER | BTN_VOLUME_UP;
        }
        return 0u;

    case BTN_PH_TAP_PULSE:
        if (phys_mask & ~BTN_POWER) {
            s->state = BTN_PH_IDLE;
            s->ticks = 0u;
            return phys_mask;
        }
        if (s->ticks > 1u) {
            --s->ticks;
            return BTN_POWER;
        }
        s->state = BTN_PH_IDLE;
        s->ticks = 0u;
        return 0u;

    case BTN_PH_CHORD_HOLD:
        if (s->ticks < BTN_POWER_CHORD_MIN_TICKS) {
            ++s->ticks;
            return BTN_POWER | BTN_VOLUME_UP | (phys_mask & BTN_VOLUME_DOWN);
        }
        if (phys_mask & BTN_POWER) {
            return BTN_POWER | BTN_VOLUME_UP | (phys_mask & BTN_VOLUME_DOWN);
        }
        s->state = BTN_PH_IDLE;
        s->ticks = 0u;
        return phys_mask;

    default:
        s->state = BTN_PH_IDLE;
        s->ticks = 0u;
        return phys_mask;
    }
}
#endif
