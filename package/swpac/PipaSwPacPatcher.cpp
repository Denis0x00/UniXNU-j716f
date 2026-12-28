// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tier 2 Trap-Once Dynamic In-Place Code Patcher (`PipaSwPacPatcher`) for Xiaomi Pad 6 (pipa, SM8250)
// under UniXNU (macOS 27 / iPadOS 26/27).
//
// Execution context & safety invariants:
//   - Called synchronously from Tier 3 (`PipaSwPac`) inside EL0 or non-reentrant EL1 trap handling.
//   - ZERO heap allocation, ZERO locks, ZERO sleeping, ZERO user-space page faults:
//     uses hardware ARM64 `AT S1E0R` / `AT S1E1R` + `PAR_EL1` to resolve VA -> PA lock-free,
//     validates Normal Cacheable memory + `[gPhysBase, gPhysBase + gPhysSize)` DRAM bounds,
//     obtains the writable kernel direct-map alias via `phystokv(pa)`, performs an atomic
//     compare-and-swap (`__atomic_compare_exchange_n`) verifying the backing word matches `orig_insn`,
//     and issues exact PoU cache coherency: `dsb ish; dc cvau; dsb ish; ic ivau; dsb ish; isb`.
//   - Strictly gated by `sw-pac-rewrite=1` AND `canonical_mode != 0`.
//   - Pure encoding/rewriting/bounds/CAS engine lives in SwPacPatcherBoard.h (host-tested by SwPacPatcherTests.c).
#include <stdint.h>
#include <stddef.h>

#include "PipaSwPacPatcher.h"
extern "C" {
#include "SwPacPatcherBoard.h"
}

extern "C" {
extern uint64_t gPhysBase;
extern uint64_t gPhysSize;
uintptr_t phystokv(uint64_t pa);
int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
int proc_selfpid(void);
void proc_selfname(char *buf, int size);
int pipa_swpac_pa_is_cs_ready(uint64_t pa) __attribute__((weak_import));
// pipa: kernel-managed pages below gPhysBase (the adopted DRAM outside the managed span; xnu-12377 patch 11).
int pipa_swpac_pa_is_managed(uint64_t pa) __attribute__((weak_import));
// pipa: the main executable's header address (xnu-12377 patch 12), for sw-pac-rewrite=2.
uint64_t pipa_swpac_main_header_va(void) __attribute__((weak_import));
int copyin_atomic32(uint64_t user_addr, uint32_t *kernel_addr);
// pipa: the reasons behind refused_fault (xnu-12377 patch 10) and the translations that failed before that check.
extern volatile uint64_t pipa_swpac_cs_refusals[7] __attribute__((weak_import));
char native_swpac_flt_row[224];
char native_swpac_exe_row[160];  // EL0 traps outside the shared cache (not rewritten), sampled; BootRamoops "swpac-exe: "  // printed by BootRamoops as "swpac-flt: "
int snprintf(char *, unsigned long, const char *, ...);

char native_swpac_patcher_row[160];
volatile uint32_t native_swpac_patcher_stats[18];
}

namespace {

volatile uint32_t gPatcherClaimed = 0u;
volatile uint32_t gPatcherReady   = 0u;
volatile uint32_t gPatcherEnabled = 0u;
volatile uint32_t gFipsPassed     = 0u;
volatile uint32_t gMainExe        = 0u;  // sw-pac-rewrite=2: main executables too, except their header pages
volatile uint64_t gExePatched = 0u, gExeHeader = 0u;  // words rewritten outside the shared region; traps left alone in header pages

int userRead32(void *, uint64_t va, uint32_t *out) {return copyin_atomic32(va, out) == 0 ? 0 : -1;}
swpac_patcher_stats_t gStats = {};
volatile uint64_t gAtFailures = 0u;  // AT S1E0R/S1E1R gave no usable PA (refused_fault without reaching the cs check)
// Why: PAR_EL1.F with a permission fault (FST 0b0011xx), with another fault, Normal-memory check, outside [gPhysBase, +gPhysSize).
volatile uint64_t gAtPerm = 0u, gAtOther = 0u, gAtDevice = 0u, gAtRange = 0u;
volatile uint32_t gAtLastFst = 0u;
volatile uint64_t gAtLastRangePa = 0u;
volatile uint64_t gAtOutside = 0u;  // accepted below gPhysBase as kernel-managed (patch 11)
volatile uint64_t gAtLastRangeVa = 0u, gCsLastVa = 0u, gCsLastPa = 0u;  // last refused user address of each kind

// Lock-free hardware VA -> PA translation via ARM64 `AT S1E0R` / `AT S1E1R` + `PAR_EL1`.
int xnuVaToPa(void *, uint64_t va, int is_el1, uint64_t *pa_out) {
#if defined(__aarch64__)
    uint64_t daif = 0ULL;
    uint64_t par  = 1ULL;
    // Mask IRQs/FIQs briefly around AT + MRS PAR_EL1 so PAR_EL1 cannot be clobbered by preemption.
    __asm__ volatile("mrs %[daif], daif\n\tmsr daifset, #3"
                     : [daif] "=r"(daif) :: "memory");
    if (is_el1) {
        __asm__ volatile("at s1e1r, %[va]\n\tisb\n\tmrs %[par], par_el1"
                         : [par] "=&r"(par) : [va] "r"(va) : "memory");
    } else {
        __asm__ volatile("at s1e0r, %[va]\n\tisb\n\tmrs %[par], par_el1"
                         : [par] "=&r"(par) : [va] "r"(va) : "memory");
    }
    __asm__ volatile("msr daif, %[daif]" :: [daif] "r"(daif) : "memory");
    int rc = swpac_par_to_pa(par, va, gPhysBase, gPhysSize, pa_out);
    if (rc != SWPAC_PATCH_OK && !(par & SWPAC_PAR_FAULT_BIT) &&
        (((par >> SWPAC_PAR_ATTR_SHIFT) & 0xffu) & SWPAC_PAR_ATTR_NORMAL_MASK) != 0u && &pipa_swpac_pa_is_managed != nullptr) {
        // Outside [gPhysBase, +gPhysSize) but Normal memory: accept a kernel-managed page (the DRAM outside the span the
        // kernel adopts; on pipa the shared cache's pages mostly live there). The code-signing check below still applies.
        const uint64_t pa = (par & SWPAC_PAR_PA_MASK) | (va & 0xfffULL);
        if (pipa_swpac_pa_is_managed(pa)) {
            *pa_out = pa;
            rc = SWPAC_PATCH_OK;
            __atomic_fetch_add(&gAtOutside, 1u, __ATOMIC_RELAXED);
        }
    }
    if (rc != SWPAC_PATCH_OK) {
        __atomic_fetch_add(&gAtFailures, 1u, __ATOMIC_RELAXED);
        if (par & SWPAC_PAR_FAULT_BIT) {
            const uint32_t fst = (uint32_t)((par >> 1) & 0x3fu);
            gAtLastFst = fst;
            __atomic_fetch_add((fst & 0x3cu) == 0x0cu ? &gAtPerm : &gAtOther, 1u, __ATOMIC_RELAXED);
        } else if ((((par >> SWPAC_PAR_ATTR_SHIFT) & 0xffu) & SWPAC_PAR_ATTR_NORMAL_MASK) == 0u) {
            __atomic_fetch_add(&gAtDevice, 1u, __ATOMIC_RELAXED);
        } else {
            gAtLastRangePa = (par & SWPAC_PAR_PA_MASK) | (va & 0xfffULL);
            gAtLastRangeVa = va;
            __atomic_fetch_add(&gAtRange, 1u, __ATOMIC_RELAXED);
        }
        return rc;
    }
    if (!is_el1 && &pipa_swpac_pa_is_cs_ready != nullptr && !pipa_swpac_pa_is_cs_ready(*pa_out)) {
        gCsLastVa = va;
        gCsLastPa = *pa_out;
        return SWPAC_PATCH_ERR_FAULT;
    }
    return SWPAC_PATCH_OK;
#else
    (void)va;
    (void)is_el1;
    (void)pa_out;
    return SWPAC_PATCH_ERR_FAULT;
#endif
}

uint32_t *xnuPaToAlias(void *, uint64_t pa) {
    if (gPhysSize != 0ULL && (pa < gPhysBase || (pa + 4ULL) > gPhysBase + gPhysSize) &&
        !(&pipa_swpac_pa_is_managed != nullptr && pipa_swpac_pa_is_managed(pa))) {
        return nullptr;
    }
    uintptr_t kv = phystokv(pa);
    return kv ? reinterpret_cast<uint32_t *>(kv) : nullptr;
}

int xnuCasU32(void *, uint32_t *alias, uint32_t *expected, uint32_t desired) {
    return __atomic_compare_exchange_n(alias, expected, desired, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
}

void xnuSyncIcache(void *, uint64_t alias_va, uint64_t exec_va) {
#if defined(__aarch64__)
    // Clean D-cache to PoU on the written kernel alias, then invalidate I-cache to PoU across ISH
    // on the execution VA (and alias VA if distinct, covering both VIPT and PIPT I-caches).
    __asm__ volatile(
        "dsb ish\n\t"
        "dc cvau, %[alias]\n\t"
        "dsb ish\n\t"
        "ic ivau, %[exec]\n\t"
        "dsb ish\n\t"
        "isb\n\t"
        :
        : [alias] "r"(alias_va), [exec] "r"(exec_va)
        : "memory"
    );
    if (alias_va != exec_va) {
        __asm__ volatile(
            "ic ivau, %[alias]\n\t"
            "dsb ish\n\t"
            "isb\n\t"
            :
            : [alias] "r"(alias_va)
            : "memory"
        );
    }
#else
    (void)alias_va;
    (void)exec_va;
#endif
}

inline void mirrorStatsToTelemetry() {
    native_swpac_patcher_stats[0]  = gStats.patched_total;
    native_swpac_patcher_stats[1]  = gStats.patched_el0;
    native_swpac_patcher_stats[2]  = gStats.patched_el1;
    native_swpac_patcher_stats[3]  = gStats.refused_mode;
    native_swpac_patcher_stats[4]  = gStats.refused_opcode;
    native_swpac_patcher_stats[5]  = gStats.refused_range;
    native_swpac_patcher_stats[6]  = gStats.refused_cas;
    native_swpac_patcher_stats[7]  = gStats.refused_fault;
    native_swpac_patcher_stats[8]  = gStats.already_patched;
    native_swpac_patcher_stats[9]  = gStats.patched_ret;
    native_swpac_patcher_stats[10] = gStats.patched_br;
    native_swpac_patcher_stats[11] = gStats.patched_blr;
    native_swpac_patcher_stats[12] = gStats.patched_nop;
    native_swpac_patcher_stats[13] = gStats.patched_ldraa;
    native_swpac_patcher_stats[14] = gPatcherEnabled;
    native_swpac_patcher_stats[15] = gStats.patched_ldapr;
    native_swpac_patcher_stats[16] = gStats.patched_pstate;
}

void formatRow() {
    snprintf(native_swpac_patcher_row, sizeof(native_swpac_patcher_row),
             // pipa: no el0/el1 split (el1 is 0 in user-only mode) so the refusal counts fit the 160-byte row at 7-digit totals.
             "en=%u tot=%u ret=%u br=%u blr=%u nop=%u ldr=%u ldapr=%u ps=%u ref(m=%u op=%u rng=%u cas=%u flt=%u)",
             gPatcherEnabled, gStats.patched_total,
             gStats.patched_ret, gStats.patched_br, gStats.patched_blr,
             gStats.patched_nop, gStats.patched_ldraa, gStats.patched_ldapr, gStats.patched_pstate,
             gStats.refused_mode, gStats.refused_opcode, gStats.refused_range,
             gStats.refused_cas, gStats.refused_fault);
}

}  // namespace

extern "C" void pipa_swpac_patcher_init(void) {
    if (__atomic_load_n(&gPatcherReady, __ATOMIC_ACQUIRE) != 0u) return;
    if (__atomic_exchange_n(&gPatcherClaimed, 1u, __ATOMIC_ACQ_REL) != 0u) {
        // Another CPU is finishing boot-arg parse; return without spinning in trap context.
        return;
    }
    uint32_t rewrite = 0u;
    if (PE_parse_boot_argn("sw-pac-rewrite", &rewrite, sizeof(rewrite)) && rewrite != 0u) {
        __atomic_store_n(&gMainExe, rewrite == 2u ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gPatcherEnabled, 1u, __ATOMIC_RELEASE);
    }
    mirrorStatsToTelemetry();
    formatRow();
    __atomic_store_n(&gPatcherReady, 1u, __ATOMIC_RELEASE);
}

extern "C" int pipa_swpac_patcher_is_enabled(void) {
    if (__atomic_load_n(&gPatcherReady, __ATOMIC_ACQUIRE) == 0u) {
        pipa_swpac_patcher_init();
    }
    return __atomic_load_n(&gPatcherEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" int pipa_swpac_try_patch(uint64_t va, uint32_t orig_insn,
                                    int is_el1, int canonical_mode) {
    if (__atomic_load_n(&gPatcherReady, __ATOMIC_ACQUIRE) == 0u) {
        pipa_swpac_patcher_init();
        if (__atomic_load_n(&gPatcherReady, __ATOMIC_ACQUIRE) == 0u) {
            return SWPAC_PATCH_ERR_DISABLED;
        }
    }
    int enabled = __atomic_load_n(&gPatcherEnabled, __ATOMIC_ACQUIRE) ? 1 : 0;
    if (!enabled) return SWPAC_PATCH_ERR_DISABLED;

    // Defer EL0 in-place patching until after early boot cc_fips_test (pid 10)
    // has verified libcorecrypto.dylib's unmodified __TEXT FIPS HMAC in RAM.
    if (!is_el1 && __atomic_load_n(&gFipsPassed, __ATOMIC_ACQUIRE) == 0u) {
        if (proc_selfpid() >= 25) {
            __atomic_store_n(&gFipsPassed, 1u, __ATOMIC_RELEASE);
        } else {
            return SWPAC_PATCH_ERR_DISABLED;
        }
    }

    // Restrict EL0 Tier 2 in-place patching to the uncompressed dyld_shared_cache
    // shared region. Standalone executables below 0x180000000
    // may be APFS decmpfs-compressed (16 KiB UPL clusters), where modifying one 4 KiB
    // page breaks decmpfs_pagein_compressed verification on sibling page-in.
    // pipa: the region is [0x180000000, 0x380000000) on this kernel (UniXNU's shared_region.h sets
    // SHARED_REGION_SIZE_ARM64 to 0x200000000 for the macOS 27 cache, about 7.2 GiB with its slide); nothing else is
    // mapped inside it. The former bound 0x280000000 left the cache's text above it (measured 2026-12-10: 0x2ce2923bc in
    // libCoreEntitlements, shared by tccd, secd, trustd) trapping on every call.
    // pipa, sw-pac-rewrite=2: code outside the region (main executables, dyld, app bundles) too, except the header pages that
    // every exec checks again (swpac_main_exe_va_allowed). XNU patch 08 covers compressed files; patch 09's checks still apply.
    const bool outsideRegion = !is_el1 && (va < 0x180000000ULL || va >= 0x380000000ULL);
    bool exeAllowed = false;
    if (outsideRegion && __atomic_load_n(&gMainExe, __ATOMIC_ACQUIRE) != 0u && &pipa_swpac_main_header_va != nullptr) {
        exeAllowed = swpac_main_exe_va_allowed(va, pipa_swpac_main_header_va(), userRead32, nullptr) != 0;
        if (!exeAllowed) __atomic_fetch_add(&gExeHeader, 1u, __ATOMIC_RELAXED);
    }
    if (outsideRegion && !exeAllowed) {
        static volatile uint64_t outsideCache = 0u;
        const uint64_t n = __atomic_add_fetch(&outsideCache, 1u, __ATOMIC_RELAXED);
        if (n == 1u || (n & 0x3ffffu) == 0u) {  // the first, then every 256 K: which code keeps trapping
            char who[17] = {};
            proc_selfname(who, sizeof who);
            snprintf(native_swpac_exe_row, sizeof native_swpac_exe_row, "n=%llu exe=%llu hdr=%llu va=%llx insn=%08x pid=%d %s",
                     (unsigned long long)n, (unsigned long long)gExePatched, (unsigned long long)gExeHeader, (unsigned long long)va, orig_insn, proc_selfpid(), who);
        }
        return SWPAC_PATCH_ERR_DISABLED;
    }

    const swpac_patcher_ops_t ops = {
        xnuVaToPa,
        xnuPaToAlias,
        xnuCasU32,
        xnuSyncIcache,
        nullptr
    };

    swpac_patcher_stats_t delta = {};
    int rc = swpac_patcher_apply(enabled, va, orig_insn, is_el1, canonical_mode, &ops, &delta);

    if (outsideRegion && rc == SWPAC_PATCH_OK) __atomic_fetch_add(&gExePatched, 1u, __ATOMIC_RELAXED);

    // Accumulate lock-free atomic counters so concurrent EL0/EL1 traps on SMP never lose counts.
    if (delta.patched_total)   __atomic_fetch_add(&gStats.patched_total,   delta.patched_total,   __ATOMIC_RELAXED);
    if (delta.patched_el0)     __atomic_fetch_add(&gStats.patched_el0,     delta.patched_el0,     __ATOMIC_RELAXED);
    if (delta.patched_el1)     __atomic_fetch_add(&gStats.patched_el1,     delta.patched_el1,     __ATOMIC_RELAXED);
    if (delta.already_patched) __atomic_fetch_add(&gStats.already_patched, delta.already_patched, __ATOMIC_RELAXED);
    if (delta.refused_mode)    __atomic_fetch_add(&gStats.refused_mode,    delta.refused_mode,    __ATOMIC_RELAXED);
    if (delta.refused_opcode)  __atomic_fetch_add(&gStats.refused_opcode,  delta.refused_opcode,  __ATOMIC_RELAXED);
    if (delta.refused_range)   __atomic_fetch_add(&gStats.refused_range,   delta.refused_range,   __ATOMIC_RELAXED);
    if (delta.refused_cas)     __atomic_fetch_add(&gStats.refused_cas,     delta.refused_cas,     __ATOMIC_RELAXED);
    if (delta.refused_fault) {
        const uint32_t faults = __atomic_add_fetch(&gStats.refused_fault, delta.refused_fault, __ATOMIC_RELAXED);
        // About every 1 M refusals (and the first): which check refused, so the refusals can be attacked by cause.
        if (faults == 1u || (faults & 0xfffffu) == 0u) {
            const volatile uint64_t *r = &pipa_swpac_cs_refusals ? pipa_swpac_cs_refusals : nullptr;
            char who[17] = {};
            proc_selfname(who, sizeof who);
            snprintf(native_swpac_flt_row, sizeof native_swpac_flt_row,
                     "n=%u out=%llu at=%llu rng=%llu va=%llx pa=%llx vm=%llu cs=%llu busy=%llu cva=%llx cpa=%llx pid=%d %s", faults, (unsigned long long)gAtOutside,
                     (unsigned long long)(gAtPerm + gAtOther + gAtDevice), (unsigned long long)gAtRange,
                     (unsigned long long)gAtLastRangeVa, (unsigned long long)gAtLastRangePa, r ? (unsigned long long)r[0] : 0ULL,
                     r ? (unsigned long long)(r[1] + r[2] + r[3] + r[4] + r[6]) : 0ULL, r ? (unsigned long long)r[5] : 0ULL,
                     (unsigned long long)gCsLastVa, (unsigned long long)gCsLastPa, proc_selfpid(), who);
        }
    }
    if (delta.patched_ret)     __atomic_fetch_add(&gStats.patched_ret,     delta.patched_ret,     __ATOMIC_RELAXED);
    if (delta.patched_br)      __atomic_fetch_add(&gStats.patched_br,      delta.patched_br,      __ATOMIC_RELAXED);
    if (delta.patched_blr)     __atomic_fetch_add(&gStats.patched_blr,     delta.patched_blr,     __ATOMIC_RELAXED);
    if (delta.patched_nop)     __atomic_fetch_add(&gStats.patched_nop,     delta.patched_nop,     __ATOMIC_RELAXED);
    if (delta.patched_ldraa)   __atomic_fetch_add(&gStats.patched_ldraa,   delta.patched_ldraa,   __ATOMIC_RELAXED);
    if (delta.patched_ldapr)   __atomic_fetch_add(&gStats.patched_ldapr,   delta.patched_ldapr,   __ATOMIC_RELAXED);
    if (delta.patched_pstate)  __atomic_fetch_add(&gStats.patched_pstate,  delta.patched_pstate,  __ATOMIC_RELAXED);

    mirrorStatsToTelemetry();
    if (rc == SWPAC_PATCH_OK && (gStats.patched_total <= 16u || (gStats.patched_total & 0xffu) == 0u)) {
        formatRow();
    }
    return rc;
}
