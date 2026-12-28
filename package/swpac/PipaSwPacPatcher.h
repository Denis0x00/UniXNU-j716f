// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public Tier 2 Trap-Once Dynamic In-Place Code Patcher C ABI and diagnostic exports for
// Xiaomi Pad 6 (pipa, SM8250) under UniXNU (macOS 27 / iPadOS 26/27).
//
// Boot argument:
//   sw-pac-rewrite=<0|1>   0 = disabled (default / safe measurement baseline);
//                          1 = enable trap-once in-place rewrite in canonical mode (`sw-pac=canonical`).
//
// Tier 2/3 contract (aligned with PipaSwPac.cpp):
//   pipa_swpac_try_patch() is weak-imported by Tier 3 (PipaSwPac) and returns 0 when the trapped
//   ARMv8.3-A instruction was safely rewritten in place and caches synchronized, or negative errno
//   when disabled, in non-canonical/QARMA mode, unrewritable opcode/range, unmapped, or CAS mismatch.
#ifndef PIPA_SWPAC_PATCHER_H
#define PIPA_SWPAC_PATCHER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Kernel initialization entry point (parses `sw-pac-rewrite=1` boot-arg; idempotent).
void pipa_swpac_patcher_init(void);

// Runtime enable/query helpers.
int pipa_swpac_patcher_is_enabled(void);

// Tier 2 trap-once in-place rewriter invoked by Tier 3 (PipaSwPac).
// Returns 0 on successful atomic rewrite + D/I-cache sync, or negative errno on refusal.
int pipa_swpac_try_patch(uint64_t va, uint32_t orig_insn, int is_el1, int canonical_mode);

// Diagnostic telemetry consumed by BootRamoops.c / PipaSwPac (weak_import).
// Index layout:
//   [0]=patched_total, [1]=patched_el0, [2]=patched_el1, [3]=refused_mode,
//   [4]=refused_opcode, [5]=refused_range, [6]=refused_cas, [7]=refused_fault,
//   [8]=already_patched, [9]=patched_ret, [10]=patched_br, [11]=patched_blr,
//   [12]=patched_nop, [13]=patched_ldraa, [14]=enabled, [15]=patched_ldapr,
//   [16]=patched_pstate, [17]=reserved.
extern char native_swpac_patcher_row[160];
extern volatile uint32_t native_swpac_patcher_stats[18];

#ifdef __cplusplus
}
#endif

#endif  // PIPA_SWPAC_PATCHER_H
