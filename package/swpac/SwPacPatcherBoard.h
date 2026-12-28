// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11/C++ Tier 2 Trap-Once Dynamic In-Place Code Patcher logic for Xiaomi Pad 6 (pipa, SM8250).
// Rewrites non-HINT ARMv8.3-A PAC instructions to exact 1-to-1 ARMv8.2-A equivalents on first trap
// in canonical mode (`sw-pac=canonical` + `sw-pac-rewrite=1`), with atomic CAS verification and
// ARM64 D/I-cache PoU coherency (`dsb ish; dc cvau; dsb ish; ic ivau; dsb ish; isb`).
//
// Host-compilable and exhaustively unit-tested by SwPacPatcherTests.c (all encodings verified via Capstone ARM64).
#ifndef PIPA_SWPAC_PATCHER_BOARD_H
#define PIPA_SWPAC_PATCHER_BOARD_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// 1. ARM64 Architectural Encodings (ARM DDI 0487 — verified via Capstone ARM64)
// ============================================================================
#define SWPAC_INSN_NOP                  0xd503201fu  // HINT #0 (NOP)
#define SWPAC_INSN_RET                  0xd65f03c0u  // RET X30
#define SWPAC_INSN_BR_BASE              0xd61f0000u  // BR Xn   (| (Rn << 5))
#define SWPAC_INSN_BLR_BASE             0xd63f0000u  // BLR Xn  (| (Rn << 5))
#define SWPAC_INSN_LDR_UOFF64_BASE      0xf9400000u  // LDR Xt, [Xn, #uimm12*8]
#define SWPAC_INSN_LDUR_SIMM9_64_BASE   0xf8400000u  // LDUR Xt, [Xn, #simm9]
#define SWPAC_INSN_LDR_PRE64_BASE       0xf8400c00u  // LDR Xt, [Xn, #simm9]!
#define SWPAC_INSN_LDAR_BASE            0x08dffc00u  // LDARB/H/32/64 (| (size<<30) | (Rn<<5) | Rt)

// ARMv8.3 FEAT_LRCPC: LDAPRB (0x38BFC000), LDAPRH (0x78BFC000), LDAPR32 (0xB8BFC000), LDAPR64 (0xF8BFC000)
// Exact ARM DDI 0487 encoding: size[31:30] 111000 101 11111 1100 00 Rn[9:5] Rt[4:0]
#define SWPAC_MASK_LDAPR_ALL            0x3ffffc00u
#define SWPAC_VAL_LDAPR_ALL             0x38bfc000u

// ARMv8.4/v8.5 PSTATE immediate forms (MSR DIT, #imm4 / MSR SSBS, #imm4 -> NOP)
// ARM DDI 0487 C6.2.192: op1=011, CRn=0100, CRm=imm[3:0], op2=010(DIT)/001(SSBS), Rt=11111
#define SWPAC_MASK_MSR_PSTATE_IMM       0xfffff0ffu
#define SWPAC_VAL_MSR_DIT_IMM           0xd503405fu  // MSR DIT, #imm
#define SWPAC_VAL_MSR_SSBS_IMM          0xd503403fu  // MSR SSBS, #imm

// Trapping ARMv8.3-A PAC / Pointer Auth / JS-Convert encodings:
#define SWPAC_INSN_RETAA                0xd65f0bffu
#define SWPAC_INSN_RETAB                0xd65f0fffu
#define SWPAC_INSN_ERETAA               0xd69f0bffu  // MUST REFUSE
#define SWPAC_INSN_ERETAB               0xd69f0fffu  // MUST REFUSE

// BRAAZ/BRABZ: bit 24 = 0, Rm[4:0] MUST be 31 (0x1f)
#define SWPAC_MASK_BRAAZ_BRABZ          0xfffff81fu
#define SWPAC_VAL_BRAAZ                 0xd61f081fu  // M=0 (bit 10 = 0), Rm=31
#define SWPAC_VAL_BRABZ                 0xd61f0c1fu  // M=1 (bit 10 = 1) -> check exact mask 0xfffffc1f below
#define SWPAC_MASK_BR_AUTHZ             0xfffffc1fu
#define SWPAC_VAL_BLRAAZ                0xd63f081fu
#define SWPAC_VAL_BLRABZ                0xd63f0c1fu

// BRAA/BRAB/BLRAA/BLRAB: bit 24 = 1, Rm[4:0] is modifier register (any 0..31)
#define SWPAC_MASK_BR_AUTH              0xfffffc00u
#define SWPAC_VAL_BRAA                  0xd71f0800u
#define SWPAC_VAL_BRAB                  0xd71f0c00u
#define SWPAC_VAL_BLRAA                 0xd73f0800u
#define SWPAC_VAL_BLRAB                 0xd73f0c00u

// Data-processing (1 source): PAC*/AUT*/XPAC* (0xDAC1xxxx)
// PACIA/B/DA/B:   bits[15:12]=0000, bits[11:10]=key, Rn=any
// AUTIA/B/DA/B:   bits[15:12]=0001, bits[11:10]=key, Rn=any
// PACIZA/B/DZA/B: bits[15:12]=0010, bits[11:10]=key, Rn MUST be 31
// AUTIZA/B/DZA/B: bits[15:12]=0011, bits[11:10]=key, Rn MUST be 31
// XPACI/XPACD:    bits[15:11]=01000, bit[10]=D,      Rn MUST be 31
#define SWPAC_MASK_PAC_AUT_2OP          0xfffff000u
#define SWPAC_VAL_PAC_2OP               0xdac10000u
#define SWPAC_VAL_AUT_2OP               0xdac11000u
#define SWPAC_MASK_PAC_AUT_1OP          0xfffff3e0u
#define SWPAC_VAL_PAC_1OP               0xdac123e0u
#define SWPAC_VAL_AUT_1OP               0xdac133e0u
#define SWPAC_MASK_XPAC                 0xfffffbe0u
#define SWPAC_VAL_XPAC                  0xdac143e0u

// Explicitly refused ARMv8.3-A opcodes (no 1-to-1 ARMv8.2-A equivalent):
#define SWPAC_MASK_PACGA                0xffe0fc00u
#define SWPAC_VAL_PACGA                 0x9ac03000u
#define SWPAC_MASK_FJCVTZS              0xfffffc00u
#define SWPAC_VAL_FJCVTZS               0x1e7e0000u

// LDRAA / LDRAB: 1111 1000 0 M 1 S imm9[8:0] W 1 Rn[4:0] Rt[4:0]
#define SWPAC_MASK_LDRAA_LDRAB          0xff200400u
#define SWPAC_VAL_LDRAA_LDRAB           0xf8200400u

// ARM64 PAR_EL1 (Address Translation Result) fields — ARM DDI 0487 D13.2.98
#define SWPAC_PAR_FAULT_BIT             (1ULL << 0)
#define SWPAC_PAR_PA_MASK               0x0000fffffffff000ULL
#define SWPAC_PAR_ATTR_SHIFT            56u
#define SWPAC_PAR_ATTR_NORMAL_MASK      0xf0u  // Device memory has ATTR[7:4] == 0

// ============================================================================
// 2. Rewrite Result Codes, Kinds & Telemetry Structures
// ============================================================================
enum swpac_patch_rc {
    SWPAC_PATCH_OK              = 0,
    SWPAC_PATCH_ERR_DISABLED    = -1,   // -EPERM: sw-pac-rewrite != 1
    SWPAC_PATCH_ERR_MODE        = -2,   // -EPERM: non-canonical / QARMA mode
    SWPAC_PATCH_ERR_ALIGN       = -22,  // -EINVAL: VA not 4-byte aligned or invalid args
    SWPAC_PATCH_ERR_OPNOTSUPP   = -95,  // -EOPNOTSUPP: ERETAA/B, PACGA, FJCVTZS, non-PAC, unallocated
    SWPAC_PATCH_ERR_RANGE       = -34,  // -ERANGE: LDRAA/B offset outside ARMv8.2 LDR/LDUR bounds
    SWPAC_PATCH_ERR_FAULT       = -14,  // -EFAULT: VA unmapped, Device memory, or PA outside DRAM
    SWPAC_PATCH_ERR_CAS         = -11,  // -EAGAIN: backing instruction word changed concurrently
};

enum swpac_rewrite_kind {
    SWPAC_RW_NONE = 0,
    SWPAC_RW_RET,
    SWPAC_RW_BR,
    SWPAC_RW_BLR,
    SWPAC_RW_NOP_PAC,
    SWPAC_RW_NOP_AUT,
    SWPAC_RW_NOP_XPAC,
    SWPAC_RW_LDR_UOFF,
    SWPAC_RW_LDUR_SIMM9,
    SWPAC_RW_LDR_PRE_SIMM9,
    SWPAC_RW_LDAR_LRCPC,
    SWPAC_RW_NOP_PSTATE_IMM,
};

typedef struct swpac_rewrite_plan {
    uint32_t orig_insn;
    uint32_t new_insn;
    uint32_t kind;
    int32_t  rc;
    int32_t  ldraa_byte_offset;
    uint8_t  rn;
    uint8_t  rt;
    uint8_t  writeback;
} swpac_rewrite_plan_t;

typedef struct swpac_patcher_stats {
    uint32_t patched_total;
    uint32_t patched_el0;
    uint32_t patched_el1;
    uint32_t already_patched;
    uint32_t refused_mode;
    uint32_t refused_opcode;
    uint32_t refused_range;
    uint32_t refused_cas;
    uint32_t refused_fault;
    uint32_t patched_ret;
    uint32_t patched_br;
    uint32_t patched_blr;
    uint32_t patched_nop;
    uint32_t patched_ldraa;
    uint32_t patched_ldapr;
    uint32_t patched_pstate;
} swpac_patcher_stats_t;

// ============================================================================
// 3. Pure 1-to-1 ARMv8.3-A -> ARMv8.2-A Instruction Rewriter
// ============================================================================
static inline int swpac_compute_rewrite(uint32_t insn, int canonical_mode,
                                        swpac_rewrite_plan_t *plan) {
    if (!plan) return SWPAC_PATCH_ERR_ALIGN;
    plan->orig_insn         = insn;
    plan->new_insn          = 0u;
    plan->kind              = SWPAC_RW_NONE;
    plan->rc                = SWPAC_PATCH_ERR_OPNOTSUPP;
    plan->ldraa_byte_offset = 0;
    plan->rn                = 0u;
    plan->rt                = 0u;
    plan->writeback         = 0u;

    // Strictly refuse ANY rewrite when not in canonical mode (e.g. sw-pac=qarma).
    if (!canonical_mode) {
        plan->rc = SWPAC_PATCH_ERR_MODE;
        return plan->rc;
    }

    // pipa: PACGA Xd, Xn, Xm -> LSL Xd, Xn, #32, the function the emulator computes for EL0 (SwPacBoard.h). EL0 only:
    // swpac_patcher_apply() refuses it at EL1.
    if ((insn & SWPAC_MASK_PACGA) == SWPAC_VAL_PACGA) {
        plan->new_insn = 0xD3607C00u | (insn & 0x3ffu);
        plan->kind     = SWPAC_RW_NOP_PAC;
        plan->rc       = SWPAC_PATCH_OK;
        return plan->rc;
    }

    // 1. Explicitly refused ARMv8.3+ instructions: ERETAA/ERETAB, FJCVTZS.
    if (insn == SWPAC_INSN_ERETAA || insn == SWPAC_INSN_ERETAB ||
        (insn & SWPAC_MASK_FJCVTZS) == SWPAC_VAL_FJCVTZS) {
        plan->rc = SWPAC_PATCH_ERR_OPNOTSUPP;
        return plan->rc;
    }

    // 2. RETAA / RETAB -> RET (0xD65F03C0)
    if (insn == SWPAC_INSN_RETAA || insn == SWPAC_INSN_RETAB) {
        plan->new_insn = SWPAC_INSN_RET;
        plan->kind     = SWPAC_RW_RET;
        plan->rn       = 30u;
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 3. BRAAZ / BRABZ / BRAA / BRAB -> BR Xn
    if ((insn & SWPAC_MASK_BR_AUTHZ) == SWPAC_VAL_BRAAZ ||
        (insn & SWPAC_MASK_BR_AUTHZ) == SWPAC_VAL_BRABZ ||
        (insn & SWPAC_MASK_BR_AUTH)  == SWPAC_VAL_BRAA  ||
        (insn & SWPAC_MASK_BR_AUTH)  == SWPAC_VAL_BRAB) {
        uint8_t rn = (uint8_t)((insn >> 5) & 31u);
        plan->new_insn = SWPAC_INSN_BR_BASE | ((uint32_t)rn << 5);
        plan->kind     = SWPAC_RW_BR;
        plan->rn       = rn;
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 4. BLRAAZ / BLRABZ / BLRAA / BLRAB -> BLR Xn
    if ((insn & SWPAC_MASK_BR_AUTHZ) == SWPAC_VAL_BLRAAZ ||
        (insn & SWPAC_MASK_BR_AUTHZ) == SWPAC_VAL_BLRABZ ||
        (insn & SWPAC_MASK_BR_AUTH)  == SWPAC_VAL_BLRAA  ||
        (insn & SWPAC_MASK_BR_AUTH)  == SWPAC_VAL_BLRAB) {
        uint8_t rn = (uint8_t)((insn >> 5) & 31u);
        plan->new_insn = SWPAC_INSN_BLR_BASE | ((uint32_t)rn << 5);
        plan->kind     = SWPAC_RW_BLR;
        plan->rn       = rn;
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 5. Non-HINT PACIA/B/DA/B, PACIZA/B/DZA/B -> NOP
    if ((insn & SWPAC_MASK_PAC_AUT_2OP) == SWPAC_VAL_PAC_2OP ||
        (insn & SWPAC_MASK_PAC_AUT_1OP) == SWPAC_VAL_PAC_1OP) {
        plan->new_insn = SWPAC_INSN_NOP;
        plan->kind     = SWPAC_RW_NOP_PAC;
        plan->rt       = (uint8_t)(insn & 31u);
        plan->rn       = (uint8_t)((insn >> 5) & 31u);
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 6. Non-HINT AUTIA/B/DA/B, AUTIZA/B/DZA/B -> NOP
    if ((insn & SWPAC_MASK_PAC_AUT_2OP) == SWPAC_VAL_AUT_2OP ||
        (insn & SWPAC_MASK_PAC_AUT_1OP) == SWPAC_VAL_AUT_1OP) {
        plan->new_insn = SWPAC_INSN_NOP;
        plan->kind     = SWPAC_RW_NOP_AUT;
        plan->rt       = (uint8_t)(insn & 31u);
        plan->rn       = (uint8_t)((insn >> 5) & 31u);
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 7. Non-HINT XPACI / XPACD (Rn MUST be 31) -> NOP
    if ((insn & SWPAC_MASK_XPAC) == SWPAC_VAL_XPAC) {
        plan->new_insn = SWPAC_INSN_NOP;
        plan->kind     = SWPAC_RW_NOP_XPAC;
        plan->rt       = (uint8_t)(insn & 31u);
        plan->rn       = 31u;
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 8. LDRAA / LDRAB -> LDR (unsigned 12-bit scaled 0..+4088), LDUR (-256..-8), or LDR pre-index (-256..+248)
    if ((insn & SWPAC_MASK_LDRAA_LDRAB) == SWPAC_VAL_LDRAA_LDRAB) {
        uint32_t s_bit = (insn >> 22) & 1u;
        uint32_t imm9  = (insn >> 12) & 0x1ffu;
        uint32_t w_bit = (insn >> 11) & 1u;
        uint8_t  rn    = (uint8_t)((insn >> 5) & 31u);
        uint8_t  rt    = (uint8_t)(insn & 31u);

        // Sign-extend 10-bit S:imm9 and scale by 8 -> range [-4096, +4088].
        uint32_t raw10 = (s_bit << 9) | imm9;
        int32_t simm10 = (raw10 & 0x200u) ? (int32_t)(raw10 | 0xfffffc00u) : (int32_t)raw10;
        int32_t byte_off = simm10 * 8;

        plan->rn                = rn;
        plan->rt                = rt;
        plan->writeback         = (uint8_t)w_bit;
        plan->ldraa_byte_offset = byte_off;

        if (w_bit == 0u) {
            // Non-writeback:
            //   [0, +4088]   -> 64-bit unsigned scaled LDR Xt, [Xn, #uimm12*8]
            //   [-256, -8]   -> 64-bit signed unscaled LDUR Xt, [Xn, #simm9]
            //   [-4096, -264]-> OUT OF RANGE -> strictly refuse!
            if (byte_off >= 0 && byte_off <= 4088) {
                uint32_t uimm12 = (uint32_t)(byte_off >> 3) & 0xfffu;
                plan->new_insn = SWPAC_INSN_LDR_UOFF64_BASE | (uimm12 << 10) | ((uint32_t)rn << 5) | rt;
                plan->kind     = SWPAC_RW_LDR_UOFF;
                plan->rc       = SWPAC_PATCH_OK;
                return SWPAC_PATCH_OK;
            }
            if (byte_off >= -256 && byte_off <= -8) {
                uint32_t enc9 = ((uint32_t)byte_off) & 0x1ffu;
                plan->new_insn = SWPAC_INSN_LDUR_SIMM9_64_BASE | (enc9 << 12) | ((uint32_t)rn << 5) | rt;
                plan->kind     = SWPAC_RW_LDUR_SIMM9;
                plan->rc       = SWPAC_PATCH_OK;
                return SWPAC_PATCH_OK;
            }
            plan->rc = SWPAC_PATCH_ERR_RANGE;
            return plan->rc;
        } else {
            // Pre-index writeback (`LDR Xt, [Xn, #simm9]!`):
            //   Refuse ARM64 CONSTRAINED UNPREDICTABLE `Rt == Rn && Rn != 31`.
            //   Valid 9-bit signed byte offset (multiple of 8): [-256, +248].
            if (rt == rn && rn != 31u) {
                plan->rc = SWPAC_PATCH_ERR_OPNOTSUPP;
                return plan->rc;
            }
            if (byte_off >= -256 && byte_off <= 248) {
                uint32_t enc9 = ((uint32_t)byte_off) & 0x1ffu;
                plan->new_insn = SWPAC_INSN_LDR_PRE64_BASE | (enc9 << 12) | ((uint32_t)rn << 5) | rt;
                plan->kind     = SWPAC_RW_LDR_PRE_SIMM9;
                plan->rc       = SWPAC_PATCH_OK;
                return SWPAC_PATCH_OK;
            }
            plan->rc = SWPAC_PATCH_ERR_RANGE;
            return plan->rc;
        }
    }

    // 9. ARMv8.3 FEAT_LRCPC: LDAPRB/LDAPRH/LDAPR(32)/LDAPR(64) -> LDARB/LDARH/LDAR(32)/LDAR(64)
    // Strictly checks all fixed opcode bits via 0x3FFFFC00u; preserves size[31:30], Rn[9:5] (incl. SP=31),
    // and Rt[4:0] (incl. WZR/XZR=31). LDAR* is strictly stronger than LDAPR* (architecturally safe).
    if ((insn & SWPAC_MASK_LDAPR_ALL) == SWPAC_VAL_LDAPR_ALL) {
        uint32_t size = (insn >> 30) & 3u;
        plan->new_insn = (size << 30) | SWPAC_INSN_LDAR_BASE | (insn & 0x3ffu);
        plan->kind     = SWPAC_RW_LDAR_LRCPC;
        plan->rn       = (uint8_t)((insn >> 5) & 31u);
        plan->rt       = (uint8_t)(insn & 31u);
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    // 10. ARMv8.4/v8.5 PSTATE immediate forms: MSR DIT, #imm / MSR SSBS, #imm -> NOP.
    // Note: system-register forms (`MSR DIT/SSBS, Xt` & `MRS Xt, DIT/SSBS`), FEAT_FCMA (`FCADD`/`FCMLA`),
    // and FEAT_FlagM (`CFINV`/`RMIF`/`SETF8`/`SETF16`) do NOT match and remain strict Tier-3 fallbacks.
    if ((insn & SWPAC_MASK_MSR_PSTATE_IMM) == SWPAC_VAL_MSR_DIT_IMM ||
        (insn & SWPAC_MASK_MSR_PSTATE_IMM) == SWPAC_VAL_MSR_SSBS_IMM) {
        plan->new_insn = SWPAC_INSN_NOP;
        plan->kind     = SWPAC_RW_NOP_PSTATE_IMM;
        plan->rc       = SWPAC_PATCH_OK;
        return SWPAC_PATCH_OK;
    }

    plan->rc = SWPAC_PATCH_ERR_OPNOTSUPP;
    return plan->rc;
}

// Validate hardware PAR_EL1 result and check DRAM bounds before phystokv().
static inline int swpac_par_to_pa(uint64_t par, uint64_t va,
                                  uint64_t phys_base, uint64_t phys_size,
                                  uint64_t *pa_out) {
    if (!pa_out) return SWPAC_PATCH_ERR_ALIGN;
    if ((par & SWPAC_PAR_FAULT_BIT) != 0ULL) return SWPAC_PATCH_ERR_FAULT;
    uint8_t attr = (uint8_t)((par >> SWPAC_PAR_ATTR_SHIFT) & 0xffu);
    if ((attr & SWPAC_PAR_ATTR_NORMAL_MASK) == 0u) return SWPAC_PATCH_ERR_FAULT;  // Refuse Device MMIO
    uint64_t pa = (par & SWPAC_PAR_PA_MASK) | (va & 0xfffULL);
    if (phys_size != 0ULL) {
        if (pa < phys_base || pa >= phys_base + phys_size || (pa + 4ULL) > phys_base + phys_size) {
            return SWPAC_PATCH_ERR_FAULT;
        }
    }
    *pa_out = pa;
    return SWPAC_PATCH_OK;
}

// ============================================================================
// 4. Platform Ops & Atomic Patching Engine (Host-Testable with Mock Ops)
// ============================================================================
typedef struct swpac_patcher_ops {
    // Translate VA -> PA (returns 0 on success, <0 on fault/device memory).
    int (*va_to_pa)(void *ctx, uint64_t va, int is_el1, uint64_t *pa_out);
    // Map PA -> writable kernel alias VA (returns NULL on invalid/unmappable PA).
    uint32_t *(*pa_to_alias)(void *ctx, uint64_t pa);
    // Atomic compare-and-swap 32-bit instruction word at `alias`.
    // Returns 1 on success, 0 on mismatch (writing observed value into `*expected`).
    int (*cas_u32)(void *ctx, uint32_t *alias, uint32_t *expected, uint32_t desired);
    // Synchronize D-cache (alias_va) -> PoU -> I-cache (exec_va & alias_va) + ISB.
    void (*sync_icache)(void *ctx, uint64_t alias_va, uint64_t exec_va);
    void *ctx;
} swpac_patcher_ops_t;

static inline void swpac_record_kind(swpac_patcher_stats_t *st, uint32_t kind) {
    switch (kind) {
    case SWPAC_RW_RET:            st->patched_ret++; break;
    case SWPAC_RW_BR:             st->patched_br++; break;
    case SWPAC_RW_BLR:            st->patched_blr++; break;
    case SWPAC_RW_NOP_PAC:
    case SWPAC_RW_NOP_AUT:
    case SWPAC_RW_NOP_XPAC:       st->patched_nop++; break;
    case SWPAC_RW_LDR_UOFF:
    case SWPAC_RW_LDUR_SIMM9:
    case SWPAC_RW_LDR_PRE_SIMM9:  st->patched_ldraa++; break;
    case SWPAC_RW_LDAR_LRCPC:     st->patched_ldapr++; break;
    case SWPAC_RW_NOP_PSTATE_IMM: st->patched_pstate++; break;
    default: break;
    }
}

static inline int swpac_patcher_apply(int enabled, uint64_t va, uint32_t orig_insn,
                                      int is_el1, int canonical_mode,
                                      const swpac_patcher_ops_t *ops,
                                      swpac_patcher_stats_t *st) {
    if (!ops || !ops->va_to_pa || !ops->pa_to_alias || !ops->cas_u32 || !ops->sync_icache) {
        return SWPAC_PATCH_ERR_ALIGN;
    }
    if (!enabled) return SWPAC_PATCH_ERR_DISABLED;
    if (!canonical_mode) {
        if (st) st->refused_mode++;
        return SWPAC_PATCH_ERR_MODE;
    }
    if ((va & 3ULL) != 0ULL) {
        if (st) st->refused_fault++;
        return SWPAC_PATCH_ERR_ALIGN;
    }

    if (is_el1 && (orig_insn & SWPAC_MASK_PACGA) == SWPAC_VAL_PACGA) {
        if (st) st->refused_opcode++;
        return SWPAC_PATCH_ERR_OPNOTSUPP;
    }

    swpac_rewrite_plan_t plan;
    int rc = swpac_compute_rewrite(orig_insn, canonical_mode, &plan);
    if (rc != SWPAC_PATCH_OK) {
        if (st) {
            if (rc == SWPAC_PATCH_ERR_RANGE) st->refused_range++;
            else if (rc == SWPAC_PATCH_ERR_MODE) st->refused_mode++;
            else st->refused_opcode++;
        }
        return rc;
    }

    uint64_t pa = 0ULL;
    rc = ops->va_to_pa(ops->ctx, va, is_el1, &pa);
    if (rc != SWPAC_PATCH_OK || (pa & 0xfffULL) != (va & 0xfffULL)) {
        if (st) st->refused_fault++;
        return SWPAC_PATCH_ERR_FAULT;
    }

    uint32_t *alias = ops->pa_to_alias(ops->ctx, pa);
    if (!alias || (((uintptr_t)alias) & 3u) != 0u) {
        if (st) st->refused_fault++;
        return SWPAC_PATCH_ERR_FAULT;
    }

    uint32_t expected = orig_insn;
    if (!ops->cas_u32(ops->ctx, alias, &expected, plan.new_insn)) {
        // Benign SMP race: another CPU already rewrote this exact instruction word.
        if (expected == plan.new_insn) {
            ops->sync_icache(ops->ctx, (uint64_t)(uintptr_t)alias, va);
            if (st) st->already_patched++;
            return SWPAC_PATCH_OK;
        }
        if (st) st->refused_cas++;
        return SWPAC_PATCH_ERR_CAS;
    }

    ops->sync_icache(ops->ctx, (uint64_t)(uintptr_t)alias, va);
    if (st) {
        st->patched_total++;
        if (is_el1) st->patched_el1++;
        else st->patched_el0++;
        swpac_record_kind(st, plan.kind);
    }
    return SWPAC_PATCH_OK;
}

#ifdef __cplusplus
}
#endif

// Main executables (sw-pac-rewrite=2). At every exec, XNU's load_machfile() reads the pages that hold the Mach-O header and
// load commands back from the page cache and checks them against the signature (mach_loader.c, "invalid initial page"). Small
// programs have code in those pages (macOS 26.7.1 xpcproxy: __text at 0x9d8, 18 PAC words in the first 4 KiB), and one rewritten
// word there makes every later exec of that file fail: launchd could start no job (perf12, 2026-12-10). So those pages stay as signed.
#define SWPAC_MH_MAGIC_64        0xfeedfacfu
#define SWPAC_MACH_HEADER_64     32ULL
#define SWPAC_HEADER_SEARCH_MAX  0x100000ULL   // above any plausible load command size: no header read beyond it

// 1 if `va` may be rewritten as far as the header rule goes. read32(ctx, va, &out) returns 0 on success; anything unknown says 0.
static inline int swpac_main_exe_va_allowed(uint64_t va, uint64_t header_va,
                                            int (*read32)(void *ctx, uint64_t va, uint32_t *out), void *ctx) {
    uint32_t magic = 0u, cmds = 0u, first = 0u;
    if (header_va == 0ULL || (header_va & 0xfffULL) != 0ULL || !read32) return 0;
    // The header page of any other image (dyld, a bundle) is recognised by its magic.
    if (read32(ctx, va & ~0xfffULL, &first) != 0 || first == SWPAC_MH_MAGIC_64) return 0;
    if (va < header_va || va - header_va >= SWPAC_HEADER_SEARCH_MAX) return 1;
    if (read32(ctx, header_va, &magic) != 0 || magic != SWPAC_MH_MAGIC_64) return 0;
    if (read32(ctx, header_va + 20ULL, &cmds) != 0 || cmds >= SWPAC_HEADER_SEARCH_MAX - 0x2000ULL) return 0;
    return va - header_va >= ((SWPAC_MACH_HEADER_64 + cmds + 0xfffULL) & ~0xfffULL);
}

#endif  // PIPA_SWPAC_PATCHER_BOARD_H
