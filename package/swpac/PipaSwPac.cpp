// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tier 3 XNU EL0+EL1 Software PAC & ARMv8.3+/v8.4+ Trap Emulator (`PipaSwPac`) for Xiaomi Pad 6 (pipa, SM8250).
//
// Emulates:
//   - FEAT_PAuth (PAC*/AUT*/XPAC*/PACGA/BRAA*/BLRAA*/RETAA/B/ERETAA/B/LDRAA/B)
//   - FEAT_JSCVT (FJCVTZS), FEAT_FRINTTS (scalar; counted with FJCVTZS)
//   - FEAT_LRCPC (LDAPRB/LDAPRH/LDAPR32/LDAPR64)
//   - FEAT_FCMA  (FCADD 4H/8H/2S/4S/2D, FCMLA vector & indexed — pure-integer IEEE-754!)
//   - FEAT_FlagM (CFINV/RMIF/SETF8/SETF16)
//   - DIT / SSBS (MRS/MSR sysreg & PSTATE immediate forms)
//
// Boot arguments:
//   sw-pac=canonical   (default) ultra-fast canonical/strip mode; invokes Tier 2 (`pipa_swpac_try_patch`)
//                      when enabled so hot sites trap at most once.
//   sw-pac=qarma       software 5-round QARMA-64 sign/auth mode using boot-derived `native_pac_keys`;
//                      Tier 2 in-place rewriting is strictly disabled in this mode.
//   sw-pac=off         disable software PAC emulation (unhandled traps fall through to XNU).
//
// Safety:
//   - Non-reentrant per-CPU EL1 fast-path guard in sleh.c prevents infinite trap recursion.
//   - EL0 instruction/memory reads use XNU `copyin()`; EL1 reads verify `kvtophys()`.
//   - All FP/complex arithmetic is pure integer; live NEON registers are accessed via pure load/store
//     (`str qN`/`ldr qN`/`fmov`) only when `CPACR_EL1.FPEN == 0b11`, never touching `FPSR`/`FPCR`.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "SwPacBoard.h"
#include "PipaSwPac.h"

extern "C" {
int snprintf(char *, unsigned long, const char *, ...);
int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#ifndef copyin
int copyin(const uint64_t user_addr, void *kernel_addr, size_t nbytes);
#endif
int copyin_atomic32(uint64_t user_addr, uint32_t *kernel_addr);
void proc_selfname(char *name, int size);
int proc_selfpid(void);
uint64_t kvtophys(uint64_t addr);
extern uint64_t native_pac_keys[11] __attribute__((weak_import));
}

// Binary-compatible mirror of XNU `arm_saved_state64_t` (`osfmk/mach/arm/_structs.h`).
struct swpac_xnu_ss64 {
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t pad;
};

// Binary-compatible mirror of XNU `arm_neon_saved_state64_t` (`osfmk/mach/arm/thread_status.h`).
// `SPILL_REGISTERS` saves q0..q31 here on exception entry and `exception_return` reloads them
// from here before `eret`, so NEON emulation MUST read/write this saved buffer to persist!
struct swpac_xnu_ns64 {
    uint64_t q[32][2];
    uint32_t fpsr;
    uint32_t fpcr;
};

char pipa_swpac_row[160];
volatile uint64_t pipa_swpac_el0_traps;
// EL0 traps re-executed instead of raising SIGILL: sr = the word at PC is already a Tier 2 replacement (another core
// patched it after this core trapped); fr = the instruction read failed (re-execution takes an ordinary fetch fault).
static volatile uint64_t pipa_swpac_stale_retry, pipa_swpac_fetch_retry;
// EL0 traps this handler declines (XNU then raises SIGILL): how many, and the last one's PC, word, class and process.
// Printed by BootRamoops as "swpac-decl: " and to the kernel log.
static volatile uint64_t pipa_swpac_declined;
extern "C" { char native_swpac_decl_row[192]; }
static void swpacNoteDeclined(uint64_t pc, uint32_t insn, uint32_t ec, int fetched) {
    const uint64_t n = __atomic_add_fetch(&pipa_swpac_declined, 1u, __ATOMIC_RELAXED);
    char who[17] = {};
    proc_selfname(who, sizeof who);
    snprintf(native_swpac_decl_row, sizeof native_swpac_decl_row, "n=%llu pc=%llx insn=%08x ec=%x fetched=%d pid=%d %s",
             (unsigned long long)n, (unsigned long long)pc, insn, ec, fetched, proc_selfpid(), who);
}
static volatile uint64_t pipa_swpac_fetch_fail_pc;  // a second failed read at the same PC falls back to SIGILL

static inline int swpacRetryFailedFetch(uint64_t pc) {
    if (__atomic_exchange_n(&pipa_swpac_fetch_fail_pc, pc, __ATOMIC_RELAXED) == pc) {
        __atomic_store_n(&pipa_swpac_fetch_fail_pc, 0ULL, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_add_fetch(&pipa_swpac_fetch_retry, 1ULL, __ATOMIC_RELAXED);
    return 1;
}
volatile uint64_t pipa_swpac_el1_traps;
volatile uint64_t pipa_swpac_patched;
volatile uint64_t pipa_swpac_ldraa;
volatile uint64_t pipa_swpac_fjcvtzs;
volatile uint64_t pipa_swpac_ldapr;
volatile uint64_t pipa_swpac_fcma;
volatile uint64_t pipa_swpac_flagm;
volatile uint64_t pipa_swpac_pstate;
volatile uint64_t pipa_swpac_sha3;
volatile uint64_t pipa_swpac_mem_faults;
volatile uint64_t pipa_swpac_fast_hits;
volatile uint32_t pipa_swpac_mode = SWPAC_MODE_CANONICAL;

// pipa diagnostic (kern.pipa_swpac): which instructions still trap after the rewrite. A trap that the rewriter did not
// remove is counted, and every 1024th is kept with its process. Read by PipaProf.c; unlocked, a torn sample is harmless.
struct SwPacOtherSample {uint32_t insn, pid; uint64_t pc; char name[16];};
static constexpr unsigned kOtherSamples = 128;
static SwPacOtherSample *gOtherSamples;  // allocated at start: the kernel's __DATA has no room for it
static volatile uint64_t gOtherTraps;
static void swpacNoteOther(uint32_t insn, uint64_t pc) {
    const uint64_t n = __atomic_add_fetch(&gOtherTraps, 1ULL, __ATOMIC_RELAXED);
    SwPacOtherSample *samples = __atomic_load_n(&gOtherSamples, __ATOMIC_ACQUIRE);
    if (!samples || (n & 0x3ffu)) return;
    SwPacOtherSample &sample = samples[(n >> 10) % kOtherSamples];
    sample.insn = insn;
    sample.pc = pc;
    sample.pid = static_cast<uint32_t>(proc_selfpid());
    char name[17] = {};
    proc_selfname(name, sizeof name);
    memcpy(sample.name, name, sizeof sample.name);
}

namespace {

struct swpac_config gCfg = {
    SWPAC_MODE_CANONICAL,
    SWPAC_DEFAULT_VA_BITS,
    {
        { 0x9E3779B97F4A7C15ULL, 0xBF58476D1CE4E5B9ULL },
        { 0x94D049BB133111EBULL, 0xD6E8FEB86659FD93ULL },
        { 0xA0761D6478BD642FULL, 0xE7037ED1A0B428DBULL },
        { 0x8EBC6AF09C88C6E3ULL, 0x589965CC75374CC3ULL },
        { 0x1D8E4E27C47D124FULL, 0xEB44ACCAB455D165ULL },
    },
};

PipaSwPac *gService = nullptr;

// Keep the common EL0 count local to each SM8250 core. The eight pipa
// MPIDRs differ in Aff1. Unknown affinities use the original counters.
struct alignas(128) CoreTrapCounter {
    uint64_t hits;
};
CoreTrapCounter gCanonicalEl0[8];
uint32_t gLocalFastCounters;
uint64_t gProcessSamples[4][2];  // WindowServer, loginwindow, lsd, other; return and other PAC
constexpr unsigned kPidLimit = 2048;
constexpr unsigned kPidClassCount = 3;
struct PidSample {
    uint32_t nameState;
    char name[32];
    uint32_t counts[kPidClassCount];
};
struct PidSamplingState {
    PidSample samples[kPidLimit];
    uint32_t previous[kPidLimit][kPidClassCount];
    uint32_t outside, previousOutside;
};
PidSamplingState *gPidSampling;

__attribute__((noinline)) void recordPidSample(uint32_t insn) {
    PidSamplingState *state = __atomic_load_n(&gPidSampling, __ATOMIC_ACQUIRE);
    if (!state) return;
    const unsigned pid = static_cast<unsigned>(proc_selfpid());
    if (pid == 0 || pid >= kPidLimit) {
        __atomic_fetch_add(&state->outside, 1U, __ATOMIC_RELAXED);
        return;
    }

    PidSample &sample = state->samples[pid];
    uint32_t empty = 0;
    if (__atomic_load_n(&sample.nameState, __ATOMIC_RELAXED) == 0 &&
        __atomic_compare_exchange_n(&sample.nameState, &empty, 1U, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        proc_selfname(sample.name, sizeof sample.name);
        for (char &ch : sample.name) {
            if (ch && (ch <= ' ' || ch > '~')) ch = '_';
        }
        __atomic_store_n(&sample.nameState, 2U, __ATOMIC_RELEASE);
    }

    const swpac_op op = swpac_decode(insn).op;
    const bool branch = op >= SWPAC_OP_BRAA && op <= SWPAC_OP_BLRABZ;
    const unsigned kind = swpac_is_authenticated_return(insn) ? 0U : (branch ? 1U : 2U);
    __atomic_fetch_add(&sample.counts[kind], 1U, __ATOMIC_RELAXED);
}

__attribute__((noinline)) void recordProcessSample(bool isReturn) {
    char name[32];
    proc_selfname(name, sizeof name);
    unsigned process = 3U;
    if (!strcmp(name, "WindowServer")) process = 0U;
    else if (!strcmp(name, "loginwindow")) process = 1U;
    else if (!strcmp(name, "lsd")) process = 2U;
    __atomic_fetch_add(&gProcessSamples[process][isReturn ? 0 : 1], 1ULL, __ATOMIC_RELAXED);
}

uint64_t canonicalEl0Hits(void) {
    uint64_t total = 0;
    for (const auto &counter : gCanonicalEl0) {
        total += __atomic_load_n(&counter.hits, __ATOMIC_RELAXED);
    }
    return total;
}

inline bool countLocalCanonicalEl0(unsigned local, uint32_t insn) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    const unsigned affinity = static_cast<unsigned>(mpidr & 0xffffU);
    const unsigned cpu = affinity >> 8;
    if ((affinity & 0xffU) || cpu >= 8 || ((mpidr >> 32) & 0xffU) ||
        ((mpidr >> 16) & 0xffU)) {
        return false;
    }
    const uint64_t count = __atomic_fetch_add(&gCanonicalEl0[cpu].hits, 1ULL, __ATOMIC_RELAXED);
    if (local == 4U || local == 5U) {
        // Take one sample per core per 32,768 hits. Vary the offset
        // between windows to avoid locking onto a repeating instruction.
        constexpr uint64_t window = 32768;
        constexpr uint64_t mask = window - 1;
        const uint64_t offset = ((count / window) * 40503ULL + cpu * 997ULL) & mask;
        if ((count & mask) == offset) {
            if (local == 5U) recordPidSample(insn);
            else recordProcessSample(swpac_is_authenticated_return(insn) != 0);
        }
    }
    return true;
}

const char *modeName(enum swpac_mode m) {
    switch (m) {
    case SWPAC_MODE_DISABLED:  return "off";
    case SWPAC_MODE_CANONICAL: return "canon";
    case SWPAC_MODE_QARMA:     return "qarma";
    default:                   return "?";
    }
}

void updateRow(void) {
    snprintf(pipa_swpac_row, sizeof pipa_swpac_row,
             "swpac: el0=%llu el1=%llu rw=%llu ldraa=%llu lrcpc=%llu fcma=%llu flagm=%llu ps=%llu fj=%llu sha3=%llu sr=%llu fr=%llu m=%s",
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_el0_traps, __ATOMIC_RELAXED) + canonicalEl0Hits()),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_el1_traps, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_patched, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_ldraa, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_ldapr, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_fcma, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_flagm, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_pstate, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_fjcvtzs, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_sha3, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_stale_retry, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&pipa_swpac_fetch_retry, __ATOMIC_RELAXED)),
             modeName(static_cast<swpac_mode>(__atomic_load_n(&pipa_swpac_mode, __ATOMIC_RELAXED))));
}

void loadBootKeys(void) {
    if (&native_pac_keys != nullptr && native_pac_keys[10] != 0ULL) {
        for (unsigned k = 0; k < SWPAC_KEY_COUNT; ++k) {
            gCfg.keys[k].lo = native_pac_keys[k * 2U];
            gCfg.keys[k].hi = native_pac_keys[k * 2U + 1U];
        }
    }
}

#if defined(__aarch64__)
bool fpEnabled(void) {
    uint64_t cpacr = 0ULL;
    __asm__ volatile("mrs %0, CPACR_EL1" : "=r"(cpacr));
    return (((cpacr >> 20) & 3ULL) == 3ULL);
}
#endif

int readLiveVec128(uint8_t vreg, uint64_t outQ[2]) {
#if defined(__aarch64__)
    if (!fpEnabled()) return -1;
    uint64_t tmp[2] __attribute__((aligned(16))) = { 0ULL, 0ULL };
    switch (vreg & 31U) {
    case  0: __asm__ volatile("str q0,  [%0]" :: "r"(tmp) : "memory"); break;
    case  1: __asm__ volatile("str q1,  [%0]" :: "r"(tmp) : "memory"); break;
    case  2: __asm__ volatile("str q2,  [%0]" :: "r"(tmp) : "memory"); break;
    case  3: __asm__ volatile("str q3,  [%0]" :: "r"(tmp) : "memory"); break;
    case  4: __asm__ volatile("str q4,  [%0]" :: "r"(tmp) : "memory"); break;
    case  5: __asm__ volatile("str q5,  [%0]" :: "r"(tmp) : "memory"); break;
    case  6: __asm__ volatile("str q6,  [%0]" :: "r"(tmp) : "memory"); break;
    case  7: __asm__ volatile("str q7,  [%0]" :: "r"(tmp) : "memory"); break;
    case  8: __asm__ volatile("str q8,  [%0]" :: "r"(tmp) : "memory"); break;
    case  9: __asm__ volatile("str q9,  [%0]" :: "r"(tmp) : "memory"); break;
    case 10: __asm__ volatile("str q10, [%0]" :: "r"(tmp) : "memory"); break;
    case 11: __asm__ volatile("str q11, [%0]" :: "r"(tmp) : "memory"); break;
    case 12: __asm__ volatile("str q12, [%0]" :: "r"(tmp) : "memory"); break;
    case 13: __asm__ volatile("str q13, [%0]" :: "r"(tmp) : "memory"); break;
    case 14: __asm__ volatile("str q14, [%0]" :: "r"(tmp) : "memory"); break;
    case 15: __asm__ volatile("str q15, [%0]" :: "r"(tmp) : "memory"); break;
    case 16: __asm__ volatile("str q16, [%0]" :: "r"(tmp) : "memory"); break;
    case 17: __asm__ volatile("str q17, [%0]" :: "r"(tmp) : "memory"); break;
    case 18: __asm__ volatile("str q18, [%0]" :: "r"(tmp) : "memory"); break;
    case 19: __asm__ volatile("str q19, [%0]" :: "r"(tmp) : "memory"); break;
    case 20: __asm__ volatile("str q20, [%0]" :: "r"(tmp) : "memory"); break;
    case 21: __asm__ volatile("str q21, [%0]" :: "r"(tmp) : "memory"); break;
    case 22: __asm__ volatile("str q22, [%0]" :: "r"(tmp) : "memory"); break;
    case 23: __asm__ volatile("str q23, [%0]" :: "r"(tmp) : "memory"); break;
    case 24: __asm__ volatile("str q24, [%0]" :: "r"(tmp) : "memory"); break;
    case 25: __asm__ volatile("str q25, [%0]" :: "r"(tmp) : "memory"); break;
    case 26: __asm__ volatile("str q26, [%0]" :: "r"(tmp) : "memory"); break;
    case 27: __asm__ volatile("str q27, [%0]" :: "r"(tmp) : "memory"); break;
    case 28: __asm__ volatile("str q28, [%0]" :: "r"(tmp) : "memory"); break;
    case 29: __asm__ volatile("str q29, [%0]" :: "r"(tmp) : "memory"); break;
    case 30: __asm__ volatile("str q30, [%0]" :: "r"(tmp) : "memory"); break;
    case 31: __asm__ volatile("str q31, [%0]" :: "r"(tmp) : "memory"); break;
    }
    outQ[0] = tmp[0];
    outQ[1] = tmp[1];
    return 0;
#else
    (void)vreg;
    (void)outQ;
    return -1;
#endif
}

int writeLiveVec128(uint8_t vreg, const uint64_t inQ[2]) {
#if defined(__aarch64__)
    if (!fpEnabled()) return -1;
    uint64_t tmp[2] __attribute__((aligned(16))) = { inQ[0], inQ[1] };
    switch (vreg & 31U) {
    case  0: __asm__ volatile("ldr q0,  [%0]" :: "r"(tmp) : "memory"); break;
    case  1: __asm__ volatile("ldr q1,  [%0]" :: "r"(tmp) : "memory"); break;
    case  2: __asm__ volatile("ldr q2,  [%0]" :: "r"(tmp) : "memory"); break;
    case  3: __asm__ volatile("ldr q3,  [%0]" :: "r"(tmp) : "memory"); break;
    case  4: __asm__ volatile("ldr q4,  [%0]" :: "r"(tmp) : "memory"); break;
    case  5: __asm__ volatile("ldr q5,  [%0]" :: "r"(tmp) : "memory"); break;
    case  6: __asm__ volatile("ldr q6,  [%0]" :: "r"(tmp) : "memory"); break;
    case  7: __asm__ volatile("ldr q7,  [%0]" :: "r"(tmp) : "memory"); break;
    case  8: __asm__ volatile("ldr q8,  [%0]" :: "r"(tmp) : "memory"); break;
    case  9: __asm__ volatile("ldr q9,  [%0]" :: "r"(tmp) : "memory"); break;
    case 10: __asm__ volatile("ldr q10, [%0]" :: "r"(tmp) : "memory"); break;
    case 11: __asm__ volatile("ldr q11, [%0]" :: "r"(tmp) : "memory"); break;
    case 12: __asm__ volatile("ldr q12, [%0]" :: "r"(tmp) : "memory"); break;
    case 13: __asm__ volatile("ldr q13, [%0]" :: "r"(tmp) : "memory"); break;
    case 14: __asm__ volatile("ldr q14, [%0]" :: "r"(tmp) : "memory"); break;
    case 15: __asm__ volatile("ldr q15, [%0]" :: "r"(tmp) : "memory"); break;
    case 16: __asm__ volatile("ldr q16, [%0]" :: "r"(tmp) : "memory"); break;
    case 17: __asm__ volatile("ldr q17, [%0]" :: "r"(tmp) : "memory"); break;
    case 18: __asm__ volatile("ldr q18, [%0]" :: "r"(tmp) : "memory"); break;
    case 19: __asm__ volatile("ldr q19, [%0]" :: "r"(tmp) : "memory"); break;
    case 20: __asm__ volatile("ldr q20, [%0]" :: "r"(tmp) : "memory"); break;
    case 21: __asm__ volatile("ldr q21, [%0]" :: "r"(tmp) : "memory"); break;
    case 22: __asm__ volatile("ldr q22, [%0]" :: "r"(tmp) : "memory"); break;
    case 23: __asm__ volatile("ldr q23, [%0]" :: "r"(tmp) : "memory"); break;
    case 24: __asm__ volatile("ldr q24, [%0]" :: "r"(tmp) : "memory"); break;
    case 25: __asm__ volatile("ldr q25, [%0]" :: "r"(tmp) : "memory"); break;
    case 26: __asm__ volatile("ldr q26, [%0]" :: "r"(tmp) : "memory"); break;
    case 27: __asm__ volatile("ldr q27, [%0]" :: "r"(tmp) : "memory"); break;
    case 28: __asm__ volatile("ldr q28, [%0]" :: "r"(tmp) : "memory"); break;
    case 29: __asm__ volatile("ldr q29, [%0]" :: "r"(tmp) : "memory"); break;
    case 30: __asm__ volatile("ldr q30, [%0]" :: "r"(tmp) : "memory"); break;
    case 31: __asm__ volatile("ldr q31, [%0]" :: "r"(tmp) : "memory"); break;
    }
    return 0;
#else
    (void)vreg;
    (void)inQ;
    return -1;
#endif
}

struct TrapMemCtx {
    int isEl1;
    swpac_xnu_ns64 *neon;
};

int safeRead32(uint64_t va, int isEl1, uint32_t *outInsn) {
    if ((va & 3ULL) != 0ULL) return -1;
    if (!isEl1) {
        // One single-copy-atomic load: Tier 2 rewrites instruction words in place from other cores, and a byte-wise copyin
        // can return a mix of the old and new word (measured 2026-12-10: d65f03ff from retab d65f0fff -> ret d65f03c0,
        // d5c123f0 from dac123f0 -> nop d503201f), which decodes as neither and ended in SIGILL.
        return copyin_atomic32(va, outInsn) == 0 ? 0 : -1;
    }
    if (kvtophys(va) == 0ULL) return -1;
    *outInsn = *reinterpret_cast<const volatile uint32_t *>(static_cast<uintptr_t>(va));
    return 0;
}

int trapReadMem(void *ctx, uint64_t addr, uint8_t sizeBytes, uint64_t *outVal) {
    if (sizeBytes != 1U && sizeBytes != 2U && sizeBytes != 4U && sizeBytes != 8U) return -1;
    TrapMemCtx *m = static_cast<TrapMemCtx *>(ctx);
    uint64_t val = 0ULL;
    if (!m->isEl1) {
        if (copyin(addr, &val, sizeBytes) != 0) return -1;
        *outVal = val;
        return 0;
    }
    if (kvtophys(addr) == 0ULL || kvtophys(addr + (uint64_t)(sizeBytes - 1U)) == 0ULL) return -1;
    memcpy(&val, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), sizeBytes);
    *outVal = val;
    return 0;
}

int trapRead64(void *ctx, uint64_t addr, uint64_t *outVal) {
    return trapReadMem(ctx, addr, 8U, outVal);
}

int trapReadFp64(void *ctx, uint8_t vreg, uint64_t *outBits) {
    TrapMemCtx *m = static_cast<TrapMemCtx *>(ctx);
    if (m && m->neon) {
        *outBits = m->neon->q[vreg & 31U][0];
        return 0;
    }
    uint64_t q[2] = { 0ULL, 0ULL };
    if (readLiveVec128(vreg, q) != 0) return -1;
    *outBits = q[0];
    return 0;
}

int trapReadVec128(void *ctx, uint8_t vreg, uint64_t outQ[2]) {
    TrapMemCtx *m = static_cast<TrapMemCtx *>(ctx);
    if (m && m->neon) {
        outQ[0] = m->neon->q[vreg & 31U][0];
        outQ[1] = m->neon->q[vreg & 31U][1];
        return 0;
    }
    return readLiveVec128(vreg, outQ);
}

int trapWriteVec128(void *ctx, uint8_t vreg, const uint64_t inQ[2]) {
    TrapMemCtx *m = static_cast<TrapMemCtx *>(ctx);
    if (m && m->neon) {
        m->neon->q[vreg & 31U][0] = inQ[0];
        m->neon->q[vreg & 31U][1] = inQ[1];
        return 0;
    }
    return writeLiveVec128(vreg, inQ);
}

inline uint64_t incRelaxed(volatile uint64_t *ctr) {
    return __atomic_fetch_add(ctr, 1ULL, __ATOMIC_RELAXED) + 1ULL;
}

inline uint64_t readSsGprXzr(const swpac_xnu_ss64 *ss, uint8_t reg) {
    if (reg < 29U) return ss->x[reg];
    if (reg == 29U) return ss->fp;
    if (reg == 30U) return ss->lr;
    return 0ULL;
}

inline void writeSsGprXzr(swpac_xnu_ss64 *ss, uint8_t reg, uint64_t val) {
    if (reg < 29U) ss->x[reg] = val;
    else if (reg == 29U) ss->fp = val;
    else if (reg == 30U) ss->lr = val;
}

} // namespace

extern "C" unsigned pipa_swpac_process_samples(char *out, unsigned cap) {
    if (__atomic_load_n(&gLocalFastCounters, __ATOMIC_RELAXED) != 4U) return 0;
    unsigned long long value[4][2];
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            value[i][j] = __atomic_load_n(&gProcessSamples[i][j], __ATOMIC_RELAXED);
        }
    }
    return snprintf(out, cap, "return/other WindowServer=%llu/%llu loginwindow=%llu/%llu lsd=%llu/%llu other=%llu/%llu",
                    value[0][0], value[0][1], value[1][0], value[1][1],
                    value[2][0], value[2][1], value[3][0], value[3][1]);
}

// Single ramoops writer. Keep interval deltas so a startup burst cannot
// hide a different process in the later lock-screen samples.
extern "C" unsigned pipa_swpac_pid_sample_rows(char rows[][112]) {
    if (__atomic_load_n(&gLocalFastCounters, __ATOMIC_RELAXED) != 5U) return 0;
    PidSamplingState *state = __atomic_load_n(&gPidSampling, __ATOMIC_ACQUIRE);
    if (!state) return 0;
    struct Rank {
        unsigned pid;
        uint32_t counts[kPidClassCount];
        uint32_t total;
    };
    Rank top[8] = {};
    uint32_t total = 0;
    for (unsigned pid = 1; pid < kPidLimit; ++pid) {
        Rank sample = {pid, {}, 0};
        for (unsigned i = 0; i < kPidClassCount; ++i) {
            const uint32_t count = __atomic_load_n(&state->samples[pid].counts[i], __ATOMIC_RELAXED);
            sample.counts[i] = count - state->previous[pid][i];
            state->previous[pid][i] = count;
            sample.total += sample.counts[i];
        }
        total += sample.total;
        for (unsigned i = 0; i < 8; ++i) {
            if (sample.total <= top[i].total) continue;
            const Rank displaced = top[i];
            top[i] = sample;
            sample = displaced;
        }
    }

    unsigned used = 1;
    uint32_t shown = 0;
    for (const Rank &rank : top) {
        if (!rank.total) break;
        const PidSample &sample = state->samples[rank.pid];
        const char *name = __atomic_load_n(&sample.nameState, __ATOMIC_ACQUIRE) == 2U && sample.name[0]
            ? sample.name : "?";
        snprintf(rows[used++], 112, "p%u %s return=%u branch=%u data=%u",
                 rank.pid, name, rank.counts[0], rank.counts[1], rank.counts[2]);
        shown += rank.total;
    }
    const uint32_t outside = __atomic_load_n(&state->outside, __ATOMIC_RELAXED);
    snprintf(rows[0], 112, "interval=%u shown=%u outside=%u", total, shown, outside - state->previousOutside);
    state->previousOutside = outside;
    return used;
}

extern "C" void pipa_swpac_refresh_row(void) {
    updateRow();
}

OSDefineMetaClassAndStructors(PipaSwPac, IOService)

bool PipaSwPac::start(IOService *provider) {
    if (provider && !IOService::start(provider)) return false;
    setName("PipaSwPac");
    if (!gOtherSamples) __atomic_store_n(&gOtherSamples, static_cast<SwPacOtherSample *>(IOMallocZero(kOtherSamples * sizeof(SwPacOtherSample))), __ATOMIC_RELEASE);
    publishTelemetry();
    registerService();
    return true;
}

void PipaSwPac::stop(IOService *provider) {
    if (provider) IOService::stop(provider);
}

void PipaSwPac::publishTelemetry(void) {
    setProperty("Mode", modeName(gCfg.mode));
    setProperty("VABits", static_cast<uint64_t>(gCfg.va_bits), 32);
    setProperty("EL0Traps", __atomic_load_n(&pipa_swpac_el0_traps, __ATOMIC_RELAXED) + canonicalEl0Hits(), 64);
    setProperty("EL1Traps", static_cast<uint64_t>(pipa_swpac_el1_traps), 64);
    setProperty("Tier2Patched", static_cast<uint64_t>(pipa_swpac_patched), 64);
    setProperty("LDRAAEmulated", static_cast<uint64_t>(pipa_swpac_ldraa), 64);
    setProperty("FJCVTZSEmulated", static_cast<uint64_t>(pipa_swpac_fjcvtzs), 64);
    setProperty("LRCPCEmulated", static_cast<uint64_t>(pipa_swpac_ldapr), 64);
    setProperty("FCMAEmulated", static_cast<uint64_t>(pipa_swpac_fcma), 64);
    setProperty("FlagMEmulated", static_cast<uint64_t>(pipa_swpac_flagm), 64);
    setProperty("PstateEmulated", static_cast<uint64_t>(pipa_swpac_pstate), 64);
    setProperty("SHA3Emulated", static_cast<uint64_t>(pipa_swpac_sha3), 64);
    setProperty("MemoryFaults", static_cast<uint64_t>(pipa_swpac_mem_faults), 64);
    setProperty("FastPathHits", __atomic_load_n(&pipa_swpac_fast_hits, __ATOMIC_RELAXED) + canonicalEl0Hits(), 64);
    setProperty("Tier2Available", (&pipa_swpac_try_patch != nullptr) ? 1ULL : 0ULL, 32);
}

extern "C" uint64_t pipa_swpac_sign_user_ptr(uint64_t ptr, uint32_t key_id, uint64_t discriminator) {
    enum swpac_key_id k = (key_id < SWPAC_KEY_COUNT) ? static_cast<enum swpac_key_id>(key_id) : SWPAC_KEY_IA;
    uint8_t isData = (k == SWPAC_KEY_DA || k == SWPAC_KEY_DB) ? 1U : 0U;
    return swpac_add_pac(ptr, discriminator, k, isData, &gCfg);
}

// Keep decoder and full emulation state off the early authenticated-return
// path. The caller validates the exception and fetches the instruction once.
static __attribute__((noinline)) int
handleDecodedInstruction(swpac_xnu_ss64 *ss, swpac_xnu_ns64 *ns, uint64_t pc,
                         uint32_t insn, int is_el1) {
    // Fast O(1) top-byte pre-filter: bail out immediately for non-emulated UNDEF opcodes.
    if (__builtin_expect(!swpac_may_be_emulated(insn), 0)) return 0;

    struct swpac_decoded d = swpac_decode(insn);
    if (__builtin_expect(d.op == SWPAC_OP_NONE || (d.priv_el1 && !is_el1), 0)) return 0;

    // Zero-copy fast path for pure 128-bit NEON crypto (FEAT_SHA3: EOR3/BCAX/RAX1/XAR & FEAT_SHA512):
    // operates directly on saved `arm_neon_saved_state64_t` (persisted across `exception_return` `ldp q0..q31`).
    if (ns && swpac_op_is_neon_crypto(d.op)) {
        swpac_exec_neon_crypto_direct(ns->q, &d);
        ss->pc = pc + 4ULL;
        incRelaxed(&pipa_swpac_sha3);
        incRelaxed(&pipa_swpac_fast_hits);
        incRelaxed(is_el1 ? &pipa_swpac_el1_traps : &pipa_swpac_el0_traps);
        return 1;
    }

    // Zero-copy canonical fast path for pure GPR/PC FEAT_PAuth ops (PAC*/AUT*/XPAC*/BRAA*/BLRAA*/RETAA/B):
    // updates only the 1-2 touched registers directly in `ss` without a 272-byte stack copy or barriers.
    if (__builtin_expect(gCfg.mode == SWPAC_MODE_CANONICAL && swpac_op_is_fast_canonical(d.op), 1)) {
        uint8_t vb = gCfg.va_bits;
        if (d.op >= SWPAC_OP_PACIA && d.op <= SWPAC_OP_XPACD) {
            if (d.rd < 31U) {
                uint64_t ptr = readSsGprXzr(ss, d.rd);
                writeSsGprXzr(ss, d.rd, swpac_strip_ptr(ptr, d.is_data, vb));
            }
            ss->pc = pc + 4ULL;
        } else if (d.op == SWPAC_OP_RETAA || d.op == SWPAC_OP_RETAB) {
            ss->pc = swpac_strip_ptr(ss->lr, 0U, vb);
        } else if (d.op >= SWPAC_OP_BRAA && d.op <= SWPAC_OP_BRABZ) {
            uint64_t target = readSsGprXzr(ss, d.rn);
            ss->pc = swpac_strip_ptr(target, 0U, vb);
        } else {
            uint64_t target = readSsGprXzr(ss, d.rn);
            ss->lr = pc + 4ULL;
            ss->pc = swpac_strip_ptr(target, 0U, vb);
        }

        // This mode is selected only when Tier 2 is off. A single
        // core-local counter covers both the EL0 and fast-path counts.
        const unsigned local = !is_el1 ? __atomic_load_n(&gLocalFastCounters, __ATOMIC_RELAXED) : 0U;
        if (local && countLocalCanonicalEl0(local, insn)) {
            return 1;
        }
        incRelaxed(&pipa_swpac_fast_hits);
        incRelaxed(is_el1 ? &pipa_swpac_el1_traps : &pipa_swpac_el0_traps);

        if (&pipa_swpac_try_patch != nullptr) {
            if (pipa_swpac_try_patch(pc, insn, is_el1, 1) == 0) {
                incRelaxed(&pipa_swpac_patched);
            } else {
                swpacNoteOther(insn, pc);
            }
        }
        return 1;
    }

    struct swpac_cpu_state st;
    for (unsigned i = 0; i < 29U; ++i) st.x[i] = ss->x[i];
    st.x[29]      = ss->fp;
    st.x[30]      = ss->lr;
    st.sp         = ss->sp;
    st.pc         = ss->pc;
    st.cpsr       = ss->cpsr;
    st.is_el1     = is_el1 ? 1U : 0U;
    st.elr_nested = ss->pc;

    TrapMemCtx mctx = { is_el1, ns };
    struct swpac_mem_ops mops = { &mctx, trapRead64, trapReadFp64, trapReadMem, trapReadVec128, trapWriteVec128 };
    struct swpac_exec_result res;
    swpac_emulate_decoded(&st, &d, &gCfg, &mops, &res);

    if (res.status == SWPAC_RES_UNHANDLED) return 0;
    if (res.status == SWPAC_RES_MEM_FAULT || res.status == SWPAC_RES_FP_FAULT) {
        incRelaxed(&pipa_swpac_mem_faults);
        return 0;
    }

    for (unsigned i = 0; i < 29U; ++i) ss->x[i] = st.x[i];
    ss->fp   = st.x[29];
    ss->lr   = st.x[30];
    ss->sp   = st.sp;
    ss->pc   = st.pc;
    ss->cpsr = st.cpsr;

    incRelaxed(is_el1 ? &pipa_swpac_el1_traps : &pipa_swpac_el0_traps);

    switch (res.op) {
    case SWPAC_OP_LDRAA:
    case SWPAC_OP_LDRAB:
        incRelaxed(&pipa_swpac_ldraa);
        break;
    case SWPAC_OP_FJCVTZS:
    case SWPAC_OP_FRINTTS:
        incRelaxed(&pipa_swpac_fjcvtzs);
        break;
    case SWPAC_OP_LDAPRB:
    case SWPAC_OP_LDAPRH:
    case SWPAC_OP_LDAPR32:
    case SWPAC_OP_LDAPR64:
        incRelaxed(&pipa_swpac_ldapr);
        break;
    case SWPAC_OP_FCADD:
    case SWPAC_OP_FCMLA_VEC:
    case SWPAC_OP_FCMLA_IDX:
        incRelaxed(&pipa_swpac_fcma);
        break;
    case SWPAC_OP_CFINV:
    case SWPAC_OP_RMIF:
    case SWPAC_OP_SETF8:
    case SWPAC_OP_SETF16:
        incRelaxed(&pipa_swpac_flagm);
        break;
    case SWPAC_OP_MRS_DIT:
    case SWPAC_OP_MSR_DIT_REG:
    case SWPAC_OP_MSR_DIT_IMM:
    case SWPAC_OP_MRS_SSBS:
    case SWPAC_OP_MSR_SSBS_REG:
    case SWPAC_OP_MSR_SSBS_IMM:
    case SWPAC_OP_SB:
        incRelaxed(&pipa_swpac_pstate);
        break;
    case SWPAC_OP_EOR3:
    case SWPAC_OP_BCAX:
    case SWPAC_OP_RAX1:
    case SWPAC_OP_XAR:
    case SWPAC_OP_SHA512H:
    case SWPAC_OP_SHA512H2:
    case SWPAC_OP_SHA512SU0:
    case SWPAC_OP_SHA512SU1:
        incRelaxed(&pipa_swpac_sha3);
        break;
    default:
        break;
    }

    if (res.can_tier2_patch && &pipa_swpac_try_patch != nullptr) {
        int canonicalMode = (gCfg.mode == SWPAC_MODE_CANONICAL) ? 1 : 0;
        if (pipa_swpac_try_patch(pc, insn, is_el1, canonicalMode) == 0) {
            incRelaxed(&pipa_swpac_patched);
        } else {
            swpacNoteOther(insn, pc);
        }
    } else if (res.op != SWPAC_OP_FJCVTZS && res.op != SWPAC_OP_FRINTTS) {
        swpacNoteOther(insn, pc);
    }

    return 1;
}

// The exact words PipaSwPacPatcher writes over a PAC/RCpc instruction (SwPacPatcherBoard.h). None of them raises an
// uncategorized exception, so finding one at a trapping EL0 PC means the text changed between the trap and the read.
static inline bool swpacIsTier2Replacement(uint32_t insn) {
    if (insn == 0xd503201fu || insn == 0xd65f03c0u) return true;                       // NOP, RET
    if ((insn & 0xfffffc1fu) == 0xd61f0000u || (insn & 0xfffffc1fu) == 0xd63f0000u) return true;  // BR Xn, BLR Xn
    if ((insn & 0xffc00000u) == 0xf9400000u) return true;                              // LDR Xt, [Xn, #uimm]
    if ((insn & 0xffe00c00u) == 0xf8400000u || (insn & 0xffe00c00u) == 0xf8400c00u) return true;  // LDUR, LDR pre
    if ((insn & 0x3ffffc00u) == 0x08dffc00u) return true;                              // LDAR{B,H,,64}
    if ((insn & 0xfffffc00u) == 0xd3607c00u) return true;                              // LSL Xd, Xn, #32 (from PACGA)
    return false;
}

extern "C" int pipa_swpac_handle_sleh_ctx(void *arm_saved_state, void *arm_neon_state, uint64_t esr, int is_el1) {
    if (__builtin_expect(!arm_saved_state || gCfg.mode == SWPAC_MODE_DISABLED, 0)) return 0;

    uint32_t ec = static_cast<uint32_t>((esr >> SWPAC_ESR_EC_SHIFT) & SWPAC_ESR_EC_MASK);
    if (__builtin_expect(ec != SWPAC_ESR_EC_UNCATEGORIZED && ec != SWPAC_ESR_EC_PAC_FAIL, 0)) return 0;

    swpac_xnu_ss64 *ss = static_cast<swpac_xnu_ss64 *>(arm_saved_state);
    swpac_xnu_ns64 *ns = static_cast<swpac_xnu_ns64 *>(arm_neon_state);
    uint64_t pc = ss->pc;
    uint32_t insn = 0U;
    const unsigned local = !is_el1 ? __atomic_load_n(&gLocalFastCounters, __ATOMIC_RELAXED) : 0U;
    if (local >= 3U) {
        // AArch64 instructions are one aligned word. XNU's atomic copyin
        // applies the same user address validation and recoverable access.
        if (__builtin_expect((pc & 3ULL) || copyin_atomic32(pc, &insn) != 0, 0)) {
            if (pc & 3ULL) return 0;
            const int retry = swpacRetryFailedFetch(pc);
            if (!retry) swpacNoteDeclined(pc, 0u, ec, 0);
            return retry;
        }
    } else if (__builtin_expect(safeRead32(pc, is_el1, &insn) != 0, 0)) {
        if (is_el1 || (pc & 3ULL)) return 0;
        const int retry = swpacRetryFailedFetch(pc);
        if (!retry) swpacNoteDeclined(pc, 0u, ec, 0);
        return retry;
    }

    // An EL0 authenticated return in canonical mode touches only the return
    // PC. Use the same opcode test as the generic decoder, after copyin.
    if (swpac_is_authenticated_return(insn) && !is_el1 && gCfg.mode == SWPAC_MODE_CANONICAL
        && local >= 2U
        && countLocalCanonicalEl0(local, insn)) {
        ss->pc = swpac_strip_ptr(ss->lr, 0U, gCfg.va_bits);
        return 1;
    }

    // Exact authenticated branches share the generic decoder's opcode tests.
    // Read the target before updating LR because the branch can use X30.
    if (local == 6U && gCfg.mode == SWPAC_MODE_CANONICAL
        && (swpac_is_branch_zero_modifier(insn) || swpac_is_branch_register_modifier(insn))
        && countLocalCanonicalEl0(local, insn)) {
        const unsigned targetRegister = (insn >> 5) & 31U;
        const uint64_t target = readSsGprXzr(ss, targetRegister);
        if (insn & (1U << 21)) ss->lr = pc + 4ULL;
        ss->pc = swpac_strip_ptr(target, 0U, gCfg.va_bits);
        return 1;
    }

    const int handled = handleDecodedInstruction(ss, ns, pc, insn, is_el1);
    if (__builtin_expect(!handled && !is_el1 && ec == SWPAC_ESR_EC_UNCATEGORIZED && swpacIsTier2Replacement(insn), 0)) {
        incRelaxed(&pipa_swpac_stale_retry);
        return 1;  // PC unchanged: the exception return refetches the patched word.
    }
    if (__builtin_expect(!handled && !is_el1, 0)) swpacNoteDeclined(pc, insn, ec, 1);
    return handled;
}

extern "C" int pipa_swpac_handle_sleh(void *arm_saved_state, uint64_t esr, int is_el1) {
    return pipa_swpac_handle_sleh_ctx(arm_saved_state, nullptr, esr, is_el1);
}

extern "C" void pipa_swpac_probe(void) {
    char arg[32] = {0};
    if (PE_parse_boot_argn("sw-pac", arg, sizeof(arg))) {
        if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
            gCfg.mode = SWPAC_MODE_DISABLED;
        } else if (strcmp(arg, "qarma") == 0) {
            gCfg.mode = SWPAC_MODE_QARMA;
        } else {
            gCfg.mode = SWPAC_MODE_CANONICAL;
        }
    } else {
        gCfg.mode = SWPAC_MODE_CANONICAL;
    }

    unsigned rewrite = 0, local = 0;
    PE_parse_boot_argn("sw-pac-rewrite", &rewrite, sizeof(rewrite));
    PE_parse_boot_argn("sw-pac-local", &local, sizeof(local));
    if (!rewrite && local == 5U && !__atomic_load_n(&gPidSampling, __ATOMIC_RELAXED)) {
        auto *sampling = static_cast<PidSamplingState *>(IOMallocZero(sizeof(PidSamplingState)));
        if (sampling) {
            __atomic_store_n(&gPidSampling, sampling, __ATOMIC_RELEASE);
        } else {
            IOLog("PipaSwPac: PID sampler allocation failed; using mode 3\n");
            local = 3U;
        }
    }
    __atomic_store_n(&gLocalFastCounters, !rewrite && local <= 6U ? local : 0U, __ATOMIC_RELAXED);

    loadBootKeys();
    __atomic_store_n(&pipa_swpac_mode, static_cast<uint32_t>(gCfg.mode), __ATOMIC_RELAXED);
    if (!gService) {
        gService = OSTypeAlloc(PipaSwPac);
        if (gService && (!gService->init() || !gService->start(nullptr))) {
            gService->release();
            gService = nullptr;
        }
    } else {
        gService->publishTelemetry();
    }
}

extern "C" unsigned pipa_swpac_report(char *out, unsigned cap) {
    unsigned used = 0;
    int n = snprintf(out, cap, "el0=%llu fj=%llu other=%llu patched=%llu\n",
        (unsigned long long)(__atomic_load_n(&pipa_swpac_el0_traps, __ATOMIC_RELAXED) + canonicalEl0Hits()),
        (unsigned long long)pipa_swpac_fjcvtzs, (unsigned long long)gOtherTraps, (unsigned long long)pipa_swpac_patched);
    if (n > 0) used = static_cast<unsigned>(n);
    for (unsigned i = 0; gOtherSamples && i < kOtherSamples && used + 96 < cap; i++) {
        const SwPacOtherSample sample = gOtherSamples[i];
        if (!sample.insn) continue;
        char name[17] = {};
        memcpy(name, sample.name, sizeof sample.name);
        n = snprintf(out + used, cap - used, "%08x %llx %u %s\n", sample.insn, (unsigned long long)sample.pc, sample.pid, name);
        if (n > 0) used += static_cast<unsigned>(n);
    }
    return used;
}
