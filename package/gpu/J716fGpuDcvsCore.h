/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB-J716F (SM8250-AC, Adreno 650 v2.0) GPU DCVS governor core.
 *
 * Pure C host-testable frequency governor driven by the A650 GMU XO busy counter
 * (A650_GMU_PWR_CNT_XOCLK_0_L/H = 0x5044/0x5045 * 4, 19.2 MHz XO clock) and HFI
 * GX_BW_PERF_VOTE (msg 30) across the 7 verified TB-J716F OPPs (305..670 MHz).
 *
 * Modeled on upstream UniXNU-sheng GpuPowerProbe DCVS:
 *   - Rolling 1..8 tick (10..80 ms) utilization window targeting 50% busy
 *   - 85% busy for 50 ms spikes directly to max OPP (670 MHz)
 *   - Hysteresis step-down after 4+hold ticks at <= 40% projected lower-OPP busy
 *   - 80 ms idle rest followed by 50 ms wake boost to max(2*cur, 525 MHz)
 *   - Optional touch-input boost floor (525 MHz) for responsive UI gestures
 *
 * Host-tested under ASan/UBSan by package/gpu/tests/J716fGpuDcvsTest.c.
 */
#ifndef J716F_GPU_DCVS_CORE_H
#define J716F_GPU_DCVS_CORE_H

#include <stdint.h>

#define J716F_DCVS_OPP_MIN          1u
#define J716F_DCVS_OPP_MAX          7u
#define J716F_DCVS_TOUCH_FLOOR_OPP  5u /* 525 MHz */
#define J716F_DCVS_WAKE_MIN_MHZ     525u
#define J716F_DCVS_XO_HZ            19200000ULL
#define J716F_DCVS_INTERVAL_US      10000ULL
#define J716F_DCVS_SPAN_MAX         8u
#define J716F_DCVS_REST_TICKS       8u  /* 80 ms idle -> rested */
#define J716F_DCVS_WAKE_BOOST_US    50000ULL
#define J716F_DCVS_SPIKE_PERMILLE   850u
#define J716F_DCVS_SPIKE_TICKS      5u  /* 50 ms @ >=85% -> top OPP */
#define J716F_DCVS_DOWN_BASE_TICKS  4u  /* 40 ms sustained low load -> step down */
#define J716F_DCVS_HOLD_MAX_TICKS   16u

/* Verified A650 GMU core byte offsets (matching J716fA650Cp.c & Linux a6xx_gmu.xml) */
#define J716F_DCVS_GMU_XO_BUSY_L    (0x5044u * 4u)
#define J716F_DCVS_GMU_XO_BUSY_H    (0x5045u * 4u)
#define J716F_DCVS_GPU_CP_RPTR_DW   0x0806u
#define J716F_DCVS_GPU_CP_WPTR_DW   0x0807u

static const uint32_t j716f_gpu_dcvs_opp_mhz[8] = {
    0u, 305u, 400u, 442u, 490u, 525u, 587u, 670u,
};

struct j716f_gpu_dcvs_state {
    uint32_t floor_opp;
    uint32_t max_opp;
    uint32_t cur_opp;
    uint32_t span;
    uint32_t boost_ms;

    uint64_t last_xo_busy;
    uint64_t last_time_us;
    uint64_t win_busy[J716F_DCVS_SPAN_MAX];
    uint64_t win_elapsed[J716F_DCVS_SPAN_MAX];
    uint32_t win_head;
    uint32_t win_filled;

    uint32_t idle_ticks;
    uint32_t rested;
    uint32_t spike_ticks;
    uint32_t down_streak;
    uint32_t down_hold;
    uint32_t since_down_ticks;
    uint64_t wake_boost_until_us;
    uint64_t touch_boost_until_us;

    uint32_t last_util_permille;
    uint32_t ticks;
    uint32_t ups;
    uint32_t downs;
    uint32_t spikes;
    uint32_t wakes;
    uint32_t touch_boosts;
    uint32_t errors;
};

static inline uint32_t j716f_gpu_dcvs_clamp_opp(uint32_t opp) {
    if (opp < J716F_DCVS_OPP_MIN) return J716F_DCVS_OPP_MIN;
    if (opp > J716F_DCVS_OPP_MAX) return J716F_DCVS_OPP_MAX;
    return opp;
}

static inline uint32_t j716f_gpu_dcvs_opp_for_mhz(uint32_t mhz, uint32_t floor_opp, uint32_t max_opp) {
    floor_opp = j716f_gpu_dcvs_clamp_opp(floor_opp);
    max_opp = j716f_gpu_dcvs_clamp_opp(max_opp);
    if (floor_opp > max_opp) floor_opp = max_opp;
    for (uint32_t i = floor_opp; i <= max_opp; ++i) {
        if (j716f_gpu_dcvs_opp_mhz[i] >= mhz) return i;
    }
    return max_opp;
}

static inline void j716f_gpu_dcvs_init(struct j716f_gpu_dcvs_state *s,
                                       uint32_t start_opp,
                                       uint32_t floor_opp,
                                       uint32_t span,
                                       uint32_t boost_ms,
                                       uint64_t xo_busy0,
                                       uint64_t now_us) {
    if (!s) return;
    for (uint32_t i = 0; i < J716F_DCVS_SPAN_MAX; ++i) {
        s->win_busy[i] = 0ULL;
        s->win_elapsed[i] = 0ULL;
    }
    s->max_opp = J716F_DCVS_OPP_MAX;
    s->floor_opp = j716f_gpu_dcvs_clamp_opp(floor_opp);
    s->cur_opp = j716f_gpu_dcvs_clamp_opp(start_opp);
    if (s->cur_opp < s->floor_opp) s->cur_opp = s->floor_opp;
    if (span < 1u) span = 1u;
    if (span > J716F_DCVS_SPAN_MAX) span = J716F_DCVS_SPAN_MAX;
    s->span = span;
    s->boost_ms = boost_ms;
    s->last_xo_busy = xo_busy0;
    s->last_time_us = now_us;
    s->win_head = 0u;
    s->win_filled = 0u;
    s->idle_ticks = 0u;
    s->rested = 0u;
    s->spike_ticks = 0u;
    s->down_streak = 0u;
    s->down_hold = 0u;
    s->since_down_ticks = 1000u;
    s->wake_boost_until_us = 0ULL;
    s->touch_boost_until_us = 0ULL;
    s->last_util_permille = 0u;
    s->ticks = 0u;
    s->ups = 0u;
    s->downs = 0u;
    s->spikes = 0u;
    s->wakes = 0u;
    s->touch_boosts = 0u;
    s->errors = 0u;
}

static inline uint32_t j716f_gpu_dcvs_step(struct j716f_gpu_dcvs_state *s,
                                           uint64_t xo_busy_now,
                                           uint64_t now_us,
                                           int ring_pending,
                                           int touch_changed) {
    if (!s) return J716F_DCVS_OPP_MAX;
    ++s->ticks;
    if (s->since_down_ticks < 1000u) ++s->since_down_ticks;

    const uint64_t dt_us = (now_us > s->last_time_us) ? (now_us - s->last_time_us) : J716F_DCVS_INTERVAL_US;
    const uint64_t elapsed_xo = (dt_us * J716F_DCVS_XO_HZ) / 1000000ULL;
    const uint64_t denom_xo = elapsed_xo ? elapsed_xo : 1ULL;

    /* Unsigned wrap-safe delta; clamp against counter glitches > 2x elapsed */
    uint64_t busy_xo = xo_busy_now - s->last_xo_busy;
    if (busy_xo > denom_xo * 2ULL) {
        busy_xo = denom_xo;
    }
    s->last_xo_busy = xo_busy_now;
    s->last_time_us = now_us;

    /* Record sample in rolling window */
    s->win_busy[s->win_head] = busy_xo;
    s->win_elapsed[s->win_head] = denom_xo;
    s->win_head = (s->win_head + 1u) % s->span;
    if (s->win_filled < s->span) ++s->win_filled;

    uint64_t sum_busy = 0ULL, sum_elapsed = 0ULL;
    for (uint32_t i = 0; i < s->win_filled; ++i) {
        sum_busy += s->win_busy[i];
        sum_elapsed += s->win_elapsed[i];
    }
    if (sum_elapsed == 0ULL) sum_elapsed = 1ULL;

    uint64_t cur_pm64 = (busy_xo * 1000ULL) / denom_xo;
    if (cur_pm64 > 1000ULL) cur_pm64 = 1000ULL;
    uint64_t win_pm64 = (sum_busy * 1000ULL) / sum_elapsed;
    if (win_pm64 > 1000ULL) win_pm64 = 1000ULL;
    const uint32_t cur_pm = (uint32_t)cur_pm64;
    const uint32_t win_pm = (uint32_t)win_pm64;
    s->last_util_permille = win_pm;

    if (touch_changed && s->boost_ms > 0u) {
        s->touch_boost_until_us = now_us + (uint64_t)s->boost_ms * 1000ULL;
        ++s->touch_boosts;
    }

    const int touch_active = (s->boost_ms > 0u && now_us < s->touch_boost_until_us);
    uint32_t effective_floor = s->floor_opp;
    if (touch_active && effective_floor < J716F_DCVS_TOUCH_FLOOR_OPP) {
        effective_floor = (J716F_DCVS_TOUCH_FLOOR_OPP <= s->max_opp) ? J716F_DCVS_TOUCH_FLOOR_OPP : s->max_opp;
    }

    uint32_t next_opp = s->cur_opp;
    const uint32_t cur_mhz = j716f_gpu_dcvs_opp_mhz[s->cur_opp];

    /* 1. Idle rest & wake boost */
    if (busy_xo == 0ULL && !ring_pending && !touch_active) {
        if (s->idle_ticks < 1000u) ++s->idle_ticks;
        if (s->idle_ticks >= J716F_DCVS_REST_TICKS) {
            s->rested = 1u;
        }
    } else {
        if (s->rested) {
            s->rested = 0u;
            s->wake_boost_until_us = now_us + J716F_DCVS_WAKE_BOOST_US;
            uint32_t wake_mhz = cur_mhz * 2u;
            if (wake_mhz < J716F_DCVS_WAKE_MIN_MHZ) wake_mhz = J716F_DCVS_WAKE_MIN_MHZ;
            uint32_t wake_opp = j716f_gpu_dcvs_opp_for_mhz(wake_mhz, effective_floor, s->max_opp);
            if (wake_opp > next_opp) {
                next_opp = wake_opp;
                ++s->wakes;
            }
        }
        s->idle_ticks = 0u;
    }

    /* 2. Touch boost floor enforcement */
    if (next_opp < effective_floor) {
        next_opp = effective_floor;
    }

    /* 3. Sustained high-load spike directly to top OPP */
    if (cur_pm >= J716F_DCVS_SPIKE_PERMILLE) {
        ++s->spike_ticks;
        if (s->spike_ticks >= J716F_DCVS_SPIKE_TICKS && next_opp < s->max_opp) {
            next_opp = s->max_opp;
            ++s->spikes;
        }
    } else {
        s->spike_ticks = 0u;
    }

    /* 4. Normal 50%-target step-up with 1.1x hysteresis */
    if (next_opp < s->max_opp) {
        const uint32_t want_mhz = (cur_mhz * win_pm) / 500u;
        const uint32_t up_mhz = j716f_gpu_dcvs_opp_mhz[s->cur_opp + 1u];
        if (want_mhz * 10u >= up_mhz * 11u || win_pm >= 650u) {
            uint32_t up_opp = j716f_gpu_dcvs_opp_for_mhz(want_mhz > up_mhz ? want_mhz : up_mhz,
                                                         effective_floor, s->max_opp);
            if (up_opp > next_opp) next_opp = up_opp;
        }
    }

    /* 5. Hysteresis step-down when not boosted */
    const int wake_active = (now_us < s->wake_boost_until_us);
    if (next_opp > s->cur_opp) {
        s->down_streak = 0u;
        if (s->since_down_ticks <= 8u && s->down_hold < J716F_DCVS_HOLD_MAX_TICKS) {
            s->down_hold += 2u;
        }
    } else if (next_opp == s->cur_opp && s->cur_opp > effective_floor && !wake_active && !touch_active) {
        const uint32_t lower_mhz = j716f_gpu_dcvs_opp_mhz[s->cur_opp - 1u];
        /* Project busy at lower OPP: if <= 40% (0.8 * 50% target), count down */
        if ((uint64_t)cur_mhz * (uint64_t)win_pm <= (uint64_t)lower_mhz * 400ULL) {
            ++s->down_streak;
            if (s->down_streak >= J716F_DCVS_DOWN_BASE_TICKS + s->down_hold) {
                next_opp = s->cur_opp - 1u;
                s->down_streak = 0u;
                s->since_down_ticks = 0u;
                if (s->down_hold > 0u) --s->down_hold;
            }
        } else {
            s->down_streak = 0u;
        }
    } else {
        s->down_streak = 0u;
    }

    if (next_opp > s->cur_opp) {
        ++s->ups;
    } else if (next_opp < s->cur_opp) {
        ++s->downs;
    }
    s->cur_opp = next_opp;
    return next_opp;
}

#endif /* J716F_GPU_DCVS_CORE_H */
