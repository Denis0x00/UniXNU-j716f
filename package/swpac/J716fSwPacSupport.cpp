// SPDX-License-Identifier: BSD-2-Clause-Patent
// J716F platform state for the shared SM8250 ArmCpu/GopFramebuffer drivers and the
// Software PAC probe entry point.  The globals keep their upstream (sheng/pipa) names
// because the compiled ArmCpu driver references them directly.
#include <stdint.h>

extern "C" {
volatile uint32_t sheng_system_sleeping = 0;
volatile uint32_t native_external_display_active = 0;

// GopFramebuffer defines this strongly when the display archive is linked; keep the
// fallback weak so the kernel links before (and alongside) the J716F 27 display port.
volatile uint32_t native_legacy_panel_off __attribute__((weak)) = 0;

// ArmCpu uses an authenticated function pointer; the definition must be strong.
bool sheng_sched_has_active_gpu_render(void) {
    return false;
}

void pipa_swpac_patcher_init(void);
void pipa_swpac_probe(void);

void j716f_swpac_probe(void) {
    pipa_swpac_patcher_init();
    pipa_swpac_probe();
}
}
