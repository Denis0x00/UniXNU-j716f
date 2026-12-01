// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure platform PE_halt_restart dispatch policy for TB-J716F (SM8250 / PM8150).
// Host-tested under ASan/UBSan by package/power/tests/J716fPowerControlTest.c.
#ifndef J716F_POWER_CONTROL_CORE_H
#define J716F_POWER_CONTROL_CORE_H

#include <stdint.h>

// Standard IOKit/IOPlatformExpert.h PEHaltRestart action types.
enum {
    J716F_PE_HALT_CPU                       = 0u,
    J716F_PE_RESTART_CPU                    = 1u,
    J716F_PE_HANG_CPU                       = 2u,
    J716F_PE_UPS_DELAY_HALT_CPU             = 3u,
    J716F_PE_PANIC_RESTART_CPU              = 4u,
    J716F_PE_PANIC_SYNC                     = 5u,
    J716F_PE_PAGING_OFF                     = 6u,
    J716F_PE_PANIC_BEGIN                    = 7u,
    J716F_PE_PANIC_END                      = 8u,
    J716F_PE_PANIC_RESTART_CPU_NO_CALLOUTS  = 9u,
    J716F_PE_PANIC_DIAGNOSTICS_DONE         = 10u,
    J716F_PE_PANIC_DIAGNOSTICS_IN_PROGRESS  = 11u,
};

enum {
    J716F_PSCI_FID_VERSION      = 0x84000000u,
    J716F_PSCI_FID_SYSTEM_OFF   = 0x84000008u,
    J716F_PSCI_FID_SYSTEM_RESET = 0x84000009u,
    J716F_PSCI_FID_FEATURES     = 0x8400000Au,
};

// Qualcomm PM8150 PON PS_HOLD_RESET_CTL (0x5A) reset types (qcom,qpnp-power-on.h).
enum {
    J716F_PON_RESET_TYPE_WARM_RESET = 0x01u,
    J716F_PON_RESET_TYPE_SHUTDOWN   = 0x04u,
    J716F_PON_RESET_TYPE_HARD_RESET = 0x07u,
};

struct j716f_power_control_state {
    int off_available;
    int reset_available;
    int pshold_available;
    volatile int panicking;
};

struct j716f_power_control_ops {
    void (*quiesce_hardware)(void);
    void (*clear_reboot_reason)(void);
    void (*prepare_pshold)(uint8_t reset_type);
    int (*invoke_psci)(uint32_t fid);
    int (*drop_pshold)(void);
};

// Dispatches XNU PEHaltRestart requests after filesystem unmount and driver shutdown.
// Panic notifications mark `panicking` and never issue a firmware reset so retained panic
// logs/screens remain intact. Normal halt/restart quiesces OTG VBUS, clears PM8150/IMEM
// reboot reason to "normal", arms PM8150 PON_PS_HOLD_RESET_CTL, invokes PSCI SYSTEM_OFF
// or SYSTEM_RESET, and falls back to dropping SM8250 MPM_PS_HOLD if PSCI is unavailable
// or returns.
static inline int j716f_power_control_dispatch(unsigned int type,
                                               struct j716f_power_control_state *st,
                                               const struct j716f_power_control_ops *ops) {
    if (!st || !ops) return -1;

    switch (type) {
    case J716F_PE_PANIC_BEGIN:
    case J716F_PE_PANIC_END:
    case J716F_PE_PANIC_DIAGNOSTICS_DONE:
    case J716F_PE_PANIC_DIAGNOSTICS_IN_PROGRESS:
        st->panicking = 1;
        return 0;

    case J716F_PE_PANIC_RESTART_CPU:
    case J716F_PE_PANIC_RESTART_CPU_NO_CALLOUTS:
        st->panicking = 1;
        return -1;

    case J716F_PE_PANIC_SYNC:
    case J716F_PE_PAGING_OFF:
        return 0;

    case J716F_PE_HALT_CPU:
    case J716F_PE_UPS_DELAY_HALT_CPU: {
        if (st->panicking) return -1;
        if (!st->off_available && !st->pshold_available) return -1;
        if (ops->quiesce_hardware) ops->quiesce_hardware();
        if (ops->clear_reboot_reason) ops->clear_reboot_reason();
        if (ops->prepare_pshold) ops->prepare_pshold(J716F_PON_RESET_TYPE_SHUTDOWN);
        if (st->off_available && ops->invoke_psci) {
            int rc = ops->invoke_psci(J716F_PSCI_FID_SYSTEM_OFF);
            if (rc == 0) return 0;
        }
        if (st->pshold_available && ops->drop_pshold) {
            return ops->drop_pshold();
        }
        return -1;
    }

    case J716F_PE_RESTART_CPU: {
        if (st->panicking) return -1;
        if (!st->reset_available && !st->pshold_available) return -1;
        if (ops->quiesce_hardware) ops->quiesce_hardware();
        if (ops->clear_reboot_reason) ops->clear_reboot_reason();
        if (ops->prepare_pshold) ops->prepare_pshold(J716F_PON_RESET_TYPE_HARD_RESET);
        if (st->reset_available && ops->invoke_psci) {
            int rc = ops->invoke_psci(J716F_PSCI_FID_SYSTEM_RESET);
            if (rc == 0) return 0;
        }
        if (st->pshold_available && ops->drop_pshold) {
            return ops->drop_pshold();
        }
        return -1;
    }

    default:
        return -1;
    }
}

#endif // J716F_POWER_CONTROL_CORE_H
