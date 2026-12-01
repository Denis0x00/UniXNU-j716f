// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for J716fPowerControlCore.h (PE_halt_restart dispatch policy).
#include <assert.h>
#include <stdio.h>
#include "J716fPowerControlCore.h"

static unsigned g_quiesce_calls = 0u;
static unsigned g_clear_calls = 0u;
static unsigned g_prepare_calls = 0u;
static uint8_t g_last_reset_type = 0u;
static unsigned g_psci_calls = 0u;
static uint32_t g_last_fid = 0u;
static int g_psci_rc = 0;
static unsigned g_pshold_calls = 0u;

static void mock_quiesce(void) {
    ++g_quiesce_calls;
}

static void mock_clear_reason(void) {
    ++g_clear_calls;
}

static void mock_prepare_pshold(uint8_t reset_type) {
    ++g_prepare_calls;
    g_last_reset_type = reset_type;
}

static int mock_psci(uint32_t fid) {
    ++g_psci_calls;
    g_last_fid = fid;
    return g_psci_rc;
}

static int mock_drop_pshold(void) {
    ++g_pshold_calls;
    return 0;
}

static void reset_mocks(int psci_rc) {
    g_quiesce_calls = 0u;
    g_clear_calls = 0u;
    g_prepare_calls = 0u;
    g_last_reset_type = 0u;
    g_psci_calls = 0u;
    g_last_fid = 0u;
    g_psci_rc = psci_rc;
    g_pshold_calls = 0u;
}

int main(void) {
    const struct j716f_power_control_ops ops = {
        .quiesce_hardware = mock_quiesce,
        .clear_reboot_reason = mock_clear_reason,
        .prepare_pshold = mock_prepare_pshold,
        .invoke_psci = mock_psci,
        .drop_pshold = mock_drop_pshold,
    };

    // 1. Normal shutdown invokes quiesce + clear + PON SHUTDOWN + PSCI_SYSTEM_OFF.
    reset_mocks(0);
    struct j716f_power_control_state st = {
        .off_available = 1, .reset_available = 1, .pshold_available = 1, .panicking = 0
    };
    assert(j716f_power_control_dispatch(J716F_PE_HALT_CPU, &st, &ops) == 0);
    assert(g_quiesce_calls == 1u && g_clear_calls == 1u && g_prepare_calls == 1u);
    assert(g_last_reset_type == J716F_PON_RESET_TYPE_SHUTDOWN);
    assert(g_psci_calls == 1u && g_last_fid == J716F_PSCI_FID_SYSTEM_OFF);
    assert(g_pshold_calls == 0u);

    // 2. If PSCI_SYSTEM_OFF returns an error, fallback immediately drops MPM_PS_HOLD.
    reset_mocks(-1);
    assert(j716f_power_control_dispatch(J716F_PE_HALT_CPU, &st, &ops) == 0);
    assert(g_prepare_calls == 1u && g_last_reset_type == J716F_PON_RESET_TYPE_SHUTDOWN);
    assert(g_psci_calls == 1u && g_last_fid == J716F_PSCI_FID_SYSTEM_OFF);
    assert(g_pshold_calls == 1u);

    // 3. Normal restart arms PON HARD_RESET and calls PSCI_SYSTEM_RESET.
    reset_mocks(0);
    assert(j716f_power_control_dispatch(J716F_PE_RESTART_CPU, &st, &ops) == 0);
    assert(g_quiesce_calls == 1u && g_clear_calls == 1u && g_prepare_calls == 1u);
    assert(g_last_reset_type == J716F_PON_RESET_TYPE_HARD_RESET);
    assert(g_psci_calls == 1u && g_last_fid == J716F_PSCI_FID_SYSTEM_RESET);
    assert(g_pshold_calls == 0u);

    // 4. PS_HOLD-only shutdown works even when PSCI SYSTEM_OFF is unavailable.
    reset_mocks(0);
    struct j716f_power_control_state pshold_only = {
        .off_available = 0, .reset_available = 1, .pshold_available = 1, .panicking = 0
    };
    assert(j716f_power_control_dispatch(J716F_PE_HALT_CPU, &pshold_only, &ops) == 0);
    assert(g_psci_calls == 0u && g_pshold_calls == 1u && g_last_reset_type == J716F_PON_RESET_TYPE_SHUTDOWN);

    // 5. Notification events return 0 without touching hardware.
    reset_mocks(0);
    assert(j716f_power_control_dispatch(J716F_PE_PANIC_SYNC, &st, &ops) == 0);
    assert(j716f_power_control_dispatch(J716F_PE_PAGING_OFF, &st, &ops) == 0);
    assert(g_quiesce_calls == 0u && g_clear_calls == 0u && g_psci_calls == 0u && g_pshold_calls == 0u);

    // 6. Panic sequence latches panicking=1 and leaves panic screen/log intact.
    reset_mocks(0);
    assert(j716f_power_control_dispatch(J716F_PE_PANIC_BEGIN, &st, &ops) == 0);
    assert(st.panicking == 1);
    assert(j716f_power_control_dispatch(J716F_PE_PANIC_RESTART_CPU, &st, &ops) == -1);
    assert(j716f_power_control_dispatch(J716F_PE_RESTART_CPU, &st, &ops) == -1);
    assert(j716f_power_control_dispatch(J716F_PE_HALT_CPU, &st, &ops) == -1);
    assert(g_quiesce_calls == 0u && g_clear_calls == 0u && g_psci_calls == 0u && g_pshold_calls == 0u);

    // 7. Neither PSCI nor PS_HOLD available refuses cleanly.
    reset_mocks(0);
    struct j716f_power_control_state none = {
        .off_available = 0, .reset_available = 0, .pshold_available = 0, .panicking = 0
    };
    assert(j716f_power_control_dispatch(J716F_PE_HALT_CPU, &none, &ops) == -1);
    assert(g_psci_calls == 0u && g_pshold_calls == 0u);

    printf("J716fPowerControlTest: PASS\n");
    return 0;
}
