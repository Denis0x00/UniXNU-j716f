/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit test for package/gpu/J716fGpuDcvsCore.h (Adreno 650 DCVS governor). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../J716fGpuDcvsCore.h"

static uint64_t xo_for_permille(uint64_t dt_us, uint32_t permille) {
    uint64_t elapsed = (dt_us * J716F_DCVS_XO_HZ) / 1000000ULL;
    return (elapsed * (uint64_t)permille) / 1000ULL;
}

int main(void) {
    /* 1. OPP table & clamping checks */
    assert(j716f_gpu_dcvs_opp_mhz[1] == 305u);
    assert(j716f_gpu_dcvs_opp_mhz[5] == 525u);
    assert(j716f_gpu_dcvs_opp_mhz[7] == 670u);
    assert(j716f_gpu_dcvs_opp_for_mhz(200u, 1u, 7u) == 1u);
    assert(j716f_gpu_dcvs_opp_for_mhz(525u, 1u, 7u) == 5u);
    assert(j716f_gpu_dcvs_opp_for_mhz(900u, 1u, 7u) == 7u);
    assert(j716f_gpu_dcvs_opp_for_mhz(305u, 3u, 7u) == 3u);

    /* 2. Step-down from 670 MHz to floor 305 MHz under idle load */
    struct j716f_gpu_dcvs_state st;
    uint64_t t = 1000000ULL;
    uint64_t xo = 500000ULL;
    j716f_gpu_dcvs_init(&st, 7u, 1u, 4u, 1000u, xo, t);
    assert(st.cur_opp == 7u);

    /* 3 idle ticks (<4): must NOT step down yet */
    for (int i = 0; i < 3; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        uint32_t opp = j716f_gpu_dcvs_step(&st, xo, t, 0, 0);
        assert(opp == 7u);
    }
    /* 4th idle tick: steps down to 6 */
    t += J716F_DCVS_INTERVAL_US;
    assert(j716f_gpu_dcvs_step(&st, xo, t, 0, 0) == 6u);
    assert(st.downs == 1u);

    /* Continue idle until resting at floor OPP 1 (305 MHz) */
    for (int i = 0; i < 40; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        (void)j716f_gpu_dcvs_step(&st, xo, t, 0, 0);
    }
    assert(st.cur_opp == 1u);
    assert(st.rested == 1u);

    /* 3. Wake boost out of idle rest: must jump to >= 525 MHz (OPP 5 -> max(2*305=610, 525) -> 670 MHz OPP 7!) */
    t += J716F_DCVS_INTERVAL_US;
    xo += xo_for_permille(J716F_DCVS_INTERVAL_US, 100u);
    uint32_t wake_opp = j716f_gpu_dcvs_step(&st, xo, t, 1, 0);
    assert(wake_opp >= 5u);
    assert(st.wakes == 1u);
    assert(st.rested == 0u);

    /* During 50 ms wake boost, idle ticks must NOT step down */
    for (int i = 0; i < 4; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        uint32_t opp = j716f_gpu_dcvs_step(&st, xo, t, 0, 0);
        assert(opp == wake_opp);
    }

    /* 4. 85% busy for 50 ms (5 ticks) spikes directly from floor 1 to top OPP 7 */
    j716f_gpu_dcvs_init(&st, 1u, 1u, 4u, 0u, 0ULL, 2000000ULL);
    t = 2000000ULL;
    xo = 0ULL;
    for (int i = 0; i < 4; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        xo += xo_for_permille(J716F_DCVS_INTERVAL_US, 900u);
        (void)j716f_gpu_dcvs_step(&st, xo, t, 1, 0);
    }
    /* 5th 90%-busy tick triggers spike to top OPP 7 */
    t += J716F_DCVS_INTERVAL_US;
    xo += xo_for_permille(J716F_DCVS_INTERVAL_US, 900u);
    assert(j716f_gpu_dcvs_step(&st, xo, t, 1, 0) == 7u);

    /* 5. Deadband / hysteresis: ~48% busy at OPP 4 (490 MHz) stays steady without oscillating */
    j716f_gpu_dcvs_init(&st, 4u, 1u, 4u, 0u, 0ULL, 3000000ULL);
    t = 3000000ULL;
    xo = 0ULL;
    for (int i = 0; i < 20; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        xo += xo_for_permille(J716F_DCVS_INTERVAL_US, 480u);
        uint32_t opp = j716f_gpu_dcvs_step(&st, xo, t, 1, 0);
        assert(opp == 4u);
    }
    assert(st.ups == 0u && st.downs == 0u);

    /* 6. Touch boost raises floor to OPP 5 (525 MHz) for boost_ms, then decays cleanly */
    j716f_gpu_dcvs_init(&st, 1u, 1u, 4u, 100u, 0ULL, 4000000ULL);
    t = 4000000ULL;
    xo = 0ULL;
    t += J716F_DCVS_INTERVAL_US;
    assert(j716f_gpu_dcvs_step(&st, xo, t, 0, 1) == 5u);
    assert(st.touch_boosts == 1u);
    /* Still within 100 ms boost window */
    for (int i = 0; i < 8; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        assert(j716f_gpu_dcvs_step(&st, xo, t, 0, 0) == 5u);
    }
    /* Past 100 ms boost window -> steps down to 1 */
    for (int i = 0; i < 30; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        (void)j716f_gpu_dcvs_step(&st, xo, t, 0, 0);
    }
    assert(st.cur_opp == 1u);

    /* 7. Floor clamping (gpu-dcvs-min=3 -> never drops below 442 MHz) + 64-bit XO wraparound */
    j716f_gpu_dcvs_init(&st, 5u, 3u, 8u, 0u, UINT64_MAX - 1000ULL, 5000000ULL);
    t = 5000000ULL;
    xo = UINT64_MAX - 1000ULL;
    for (int i = 0; i < 30; ++i) {
        t += J716F_DCVS_INTERVAL_US;
        xo += 2000ULL; /* wraps past UINT64_MAX cleanly */
        uint32_t opp = j716f_gpu_dcvs_step(&st, xo, t, 0, 0);
        assert(opp >= 3u && opp <= 7u);
    }
    assert(st.cur_opp == 3u);

    printf("J716fGpuDcvsTest: ALL PASSED\n");
    return 0;
}
