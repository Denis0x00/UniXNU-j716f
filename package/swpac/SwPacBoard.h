// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C11 ARMv8.3+/v8.4+ Software PAC & Instruction Emulator for Xiaomi Pad 6 (pipa, SM8250 Cortex-A77/A55,
// ARMv8.2-A without hardware FEAT_PAuth, FEAT_JSCVT, FEAT_LRCPC, FEAT_FCMA, FEAT_FlagM, DIT, or SSBS).
//
// Encodings verified against ARM Architecture Reference Manual (ARM DDI 0487, A64 ISA) & Capstone 5.0.7 ARM64:
//   - FEAT_PAuth DP1:     0xDAC10000..0xDAC147FF  (PACIA/B/DA/B, PACIZA/B/DZA/B, AUTIA/B/DA/B, AUTIZA/B/DZA/B, XPACI/D)
//   - FEAT_PAuth DP2:     0x9AC03000 / 0xFFE0FC00 (PACGA Xd, Xn, Xm|SP)
//   - FEAT_PAuth Branch:  0xD61F081F..0xD73F0FFF  (BRAA/B, BRAAZ/BZ, BLRAA/B, BLRAAZ/BZ, RETAA/B, ERETAA/B)
//   - FEAT_PAuth Load:    0xF8200400 / 0xFF200400 (LDRAA/B Xt, [Xn|SP{, #simm10*8}]{!})
//   - FEAT_JSCVT:         0x1E7E0000 / 0xFFFFFC00 (FJCVTZS Wd, Dn)
//   - FEAT_LRCPC:         0x38BFC000 / 0x3FFFFC00 (LDAPRB, LDAPRH, LDAPR 32/64-bit)
//   - FEAT_FCMA:          0x2E00E400 / 0xBF20EC00 (FCADD 4H/8H/2S/4S/2D),
//                         0x2E00C400 / 0xBF20E400 (FCMLA vector 4H/8H/2S/4S/2D),
//                         0x2F001000 / 0xBF009400 (FCMLA indexed 4H/8H/4S) — pure-integer IEEE-754!
//   - FEAT_FlagM:         0xD500401F (CFINV), 0xBA000400 / 0xFFE07C10 (RMIF),
//                         0x3A00080D / 0xFFFFFC1F (SETF8), 0x3A00480D / 0xFFFFFC1F (SETF16)
//   - DIT / SSBS:         0xD53B42A0 / 0xD51B42A0 (MRS/MSR DIT Xt), 0xD503405F (MSR DIT #imm4),
//                         0xD53B42C0 / 0xD51B42C0 (MRS/MSR SSBS Xt), 0xD503403F (MSR SSBS #imm4)
//
// Modes:
//   - SWPAC_MODE_CANONICAL (default, `sw-pac=canonical`): ultra-fast strip/canonical mode aligned with
//     Tier 1 static rewriter and Tier 2 trap-once in-place patcher (`pipa_swpac_try_patch`).
//   - SWPAC_MODE_QARMA (optional, `sw-pac=qarma`): full software QARMA-64 (5-round ARMv8.3 cipher)
//     sign/auth verification with per-boot 5x128-bit keys; disables Tier 2 patching.
#ifndef PIPA_SWPAC_BOARD_H
#define PIPA_SWPAC_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Modes & Key IDs ----
enum swpac_mode {
    SWPAC_MODE_DISABLED  = 0,
    SWPAC_MODE_CANONICAL = 1,
    SWPAC_MODE_QARMA     = 2,
};

enum swpac_key_id {
    SWPAC_KEY_IA = 0,
    SWPAC_KEY_IB = 1,
    SWPAC_KEY_DA = 2,
    SWPAC_KEY_DB = 3,
    SWPAC_KEY_GA = 4,
    SWPAC_KEY_COUNT = 5,
};

// Default SM8250 / XNU 48-bit virtual address width (PAC occupies bits [54:48], plus [63:56] if !TBI).
#define SWPAC_DEFAULT_VA_BITS        48U
#define SWPAC_PSR_N_BIT              (1U << 31)
#define SWPAC_PSR_Z_BIT              (1U << 30)
#define SWPAC_PSR_C_BIT              (1U << 29)
#define SWPAC_PSR_V_BIT              (1U << 28)
#define SWPAC_PSR_NZCV_MASK          0xF0000000U
#define SWPAC_PSR_DIT_BIT            (1U << 24)
#define SWPAC_PSR_SSBS_BIT           (1U << 12)

// ESR_EL1 exception classes
#define SWPAC_ESR_EC_SHIFT           26U
#define SWPAC_ESR_EC_MASK            0x3FU
#define SWPAC_ESR_EC_UNCATEGORIZED   0x00U
#define SWPAC_ESR_EC_PAC_FAIL        0x1CU

// ---- Decoded Instruction Representation ----
enum swpac_op {
    SWPAC_OP_NONE = 0,
    // 1-source PAC/AUT/XPAC
    SWPAC_OP_PACIA,
    SWPAC_OP_PACIB,
    SWPAC_OP_PACDA,
    SWPAC_OP_PACDB,
    SWPAC_OP_PACIZA,
    SWPAC_OP_PACIZB,
    SWPAC_OP_PACDZA,
    SWPAC_OP_PACDZB,
    SWPAC_OP_AUTIA,
    SWPAC_OP_AUTIB,
    SWPAC_OP_AUTDA,
    SWPAC_OP_AUTDB,
    SWPAC_OP_AUTIZA,
    SWPAC_OP_AUTIZB,
    SWPAC_OP_AUTDZA,
    SWPAC_OP_AUTDZB,
    SWPAC_OP_XPACI,
    SWPAC_OP_XPACD,
    // 2-source generic PAC
    SWPAC_OP_PACGA,
    // Authenticated branches & returns
    SWPAC_OP_BRAA,
    SWPAC_OP_BRAB,
    SWPAC_OP_BRAAZ,
    SWPAC_OP_BRABZ,
    SWPAC_OP_BLRAA,
    SWPAC_OP_BLRAB,
    SWPAC_OP_BLRAAZ,
    SWPAC_OP_BLRABZ,
    SWPAC_OP_RETAA,
    SWPAC_OP_RETAB,
    SWPAC_OP_ERETAA,
    SWPAC_OP_ERETAB,
    // Authenticated loads
    SWPAC_OP_LDRAA,
    SWPAC_OP_LDRAB,
    // ARMv8.3 JS FP convert
    SWPAC_OP_FJCVTZS,
    // ARMv8.5 FEAT_FRINTTS, scalar S and D (Safari's JavaScript compiler emits FRINT32Z on every arm64e Mac without asking)
    SWPAC_OP_FRINTTS,
    // ARMv8.3 FEAT_LRCPC acquire loads
    SWPAC_OP_LDAPRB,
    SWPAC_OP_LDAPRH,
    SWPAC_OP_LDAPR32,
    SWPAC_OP_LDAPR64,
    // ARMv8.3 FEAT_FCMA complex vector FP
    SWPAC_OP_FCADD,
    SWPAC_OP_FCMLA_VEC,
    SWPAC_OP_FCMLA_IDX,
    // ARMv8.4 FEAT_FlagM
    SWPAC_OP_CFINV,
    SWPAC_OP_RMIF,
    SWPAC_OP_SETF8,
    SWPAC_OP_SETF16,
    // ARMv8.4/v8.5 DIT, SSBS & SB (Speculation Barrier)
    SWPAC_OP_MRS_DIT,
    SWPAC_OP_MSR_DIT_REG,
    SWPAC_OP_MSR_DIT_IMM,
    SWPAC_OP_MRS_SSBS,
    SWPAC_OP_MSR_SSBS_REG,
    SWPAC_OP_MSR_SSBS_IMM,
    SWPAC_OP_SB,
    // ARMv8.2 optional crypto: FEAT_SHA3 & FEAT_SHA512 (absent on SM8250 Kryo 585; used by FairPlayIOKit & corecrypto)
    SWPAC_OP_EOR3,
    SWPAC_OP_BCAX,
    SWPAC_OP_RAX1,
    SWPAC_OP_XAR,
    SWPAC_OP_SHA512H,
    SWPAC_OP_SHA512H2,
    SWPAC_OP_SHA512SU0,
    SWPAC_OP_SHA512SU1,
};

struct swpac_decoded {
    enum swpac_op op;
    uint8_t key;        // enum swpac_key_id
    uint8_t rd;         // destination (Rd / Rt / Vd)
    uint8_t rn;         // primary source / target / base (Rn / Vn)
    uint8_t rm;         // secondary modifier / source register (Rm / Vm)
    uint8_t is_data;    // 1 for DA/DB/XPACD/LDRAA/LDRAB, 0 for IA/IB/XPACI/branches
    uint8_t zero_mod;   // 1 when modifier is 0 (*Z variants, LDRAA/B)
    uint8_t writeback;  // LDRAA/B W bit (bit 11)
    uint8_t priv_el1;   // 1 for ERETAA/ERETAB (illegal at EL0)
    uint8_t aux0;       // FCMA: Q; LRCPC: size bytes; RMIF: shift; MSR_IMM: imm4; EOR3/BCAX: Ra; XAR: imm6
    uint8_t aux1;       // FCMA: size (1=16b, 2=32b, 3=64b); RMIF: nzcv mask
    uint8_t aux2;       // FCMA: rot (0=0, 1=90, 2=180, 3=270)
    uint8_t aux3;       // FCMA_IDX: element pair index (0..3)
    int32_t simm;       // LDRAA/B signed byte offset (S:imm9 * 8, range -4096..+4088)
};

// ---- Fast O(1) Top-Byte Pre-Filter ----
// Only 17 of 256 top-byte values (`insn >> 24`) can match any emulated ARMv8.2+/v8.3+/v8.4+ instruction.
// Rejecting the other 239/256 (93.36%) in 3 instructions lets EL0/EL1 trap handlers bail out
// immediately before decoding or copying saved register state.
static inline int swpac_may_be_emulated(uint32_t insn) {
    static const uint64_t kTop8Mask[4] = {
        /* 0x00..0x3F: 0x1E (FJCVTZS), 0x2E/0x2F (FCMA Q=0), 0x38 (LDAPRB), 0x3A (SETF8/16) */
        (1ULL << 0x1EU) | (1ULL << 0x2EU) | (1ULL << 0x2FU) | (1ULL << 0x38U) | (1ULL << 0x3AU),
        /* 0x40..0x7F: 0x6E/0x6F (FCMA Q=1), 0x78 (LDAPRH) */
        (1ULL << (0x6EU - 0x40U)) | (1ULL << (0x6FU - 0x40U)) | (1ULL << (0x78U - 0x40U)),
        /* 0x80..0xBF: 0x9A (PACGA), 0xB8 (LDAPR32), 0xBA (RMIF) */
        (1ULL << (0x9AU - 0x80U)) | (1ULL << (0xB8U - 0x80U)) | (1ULL << (0xBAU - 0x80U)),
        /* 0xC0..0xFF: 0xCE (SHA3/SHA512), 0xD5 (CFINV/DIT/SSBS), 0xD6/0xD7 (PAC br/ret), 0xDA (1-src PAC), 0xF8 (LDRAA/LDAPR64) */
        (1ULL << (0xCEU - 0xC0U)) | (1ULL << (0xD5U - 0xC0U)) | (1ULL << (0xD6U - 0xC0U))
            | (1ULL << (0xD7U - 0xC0U)) | (1ULL << (0xDAU - 0xC0U)) | (1ULL << (0xF8U - 0xC0U)),
    };
    uint32_t top8 = insn >> 24;
    return (int)((kTop8Mask[top8 >> 6] >> (top8 & 63U)) & 1ULL);
}

static inline int swpac_is_authenticated_return(uint32_t insn) {
    // RETAA and RETAB differ only in the key bit. Keep ERETAA/B separate.
    return (insn & 0xFFFFFBFFU) == 0xD65F0BFFU;
}

static inline int swpac_is_branch_zero_modifier(uint32_t insn) {
    return (insn & 0xFFDFF81FU) == 0xD61F081FU;
}

static inline int swpac_is_branch_register_modifier(uint32_t insn) {
    return (insn & 0xFFDFF800U) == 0xD71F0800U;
}

// ---- Exact ARMv8.3+/v8.4+ Instruction Decoder (Hot-First Top-Byte Dispatch) ----
static inline struct swpac_decoded swpac_decode(uint32_t insn) {
    struct swpac_decoded d;
    d.op        = SWPAC_OP_NONE;
    d.key       = SWPAC_KEY_IA;
    d.rd        = (uint8_t)(insn & 0x1FU);
    d.rn        = (uint8_t)((insn >> 5) & 0x1FU);
    d.rm        = 31U;
    d.is_data   = 0U;
    d.zero_mod  = 0U;
    d.writeback = 0U;
    d.priv_el1  = 0U;
    d.aux0      = 0U;
    d.aux1      = 0U;
    d.aux2      = 0U;
    d.aux3      = 0U;
    d.simm      = 0;

    switch (insn >> 24) {
    // ---- Hot Tier: FEAT_PAuth & FEAT_LRCPC ----
    case 0xDAU: {
        // 1. Data-processing (1 source): PACIA/B/DA/B, PACIZA/B/DZA/B, AUTIA/B/DA/B, AUTIZA/B/DZA/B, XPACI/D
        if ((insn & 0xFFFF0000U) == 0xDAC10000U) {
            uint32_t opc = (insn >> 10) & 0x3FU;
            if (opc <= 0x11U && (opc < 8U || d.rn == 31U)) {
                static const struct {
                    uint8_t op;
                    uint8_t key;
                    uint8_t is_data;
                    uint8_t zero_mod;
                } kDp1[18] = {
                    { SWPAC_OP_PACIA,  SWPAC_KEY_IA, 0U, 0U },
                    { SWPAC_OP_PACIB,  SWPAC_KEY_IB, 0U, 0U },
                    { SWPAC_OP_PACDA,  SWPAC_KEY_DA, 1U, 0U },
                    { SWPAC_OP_PACDB,  SWPAC_KEY_DB, 1U, 0U },
                    { SWPAC_OP_AUTIA,  SWPAC_KEY_IA, 0U, 0U },
                    { SWPAC_OP_AUTIB,  SWPAC_KEY_IB, 0U, 0U },
                    { SWPAC_OP_AUTDA,  SWPAC_KEY_DA, 1U, 0U },
                    { SWPAC_OP_AUTDB,  SWPAC_KEY_DB, 1U, 0U },
                    { SWPAC_OP_PACIZA, SWPAC_KEY_IA, 0U, 1U },
                    { SWPAC_OP_PACIZB, SWPAC_KEY_IB, 0U, 1U },
                    { SWPAC_OP_PACDZA, SWPAC_KEY_DA, 1U, 1U },
                    { SWPAC_OP_PACDZB, SWPAC_KEY_DB, 1U, 1U },
                    { SWPAC_OP_AUTIZA, SWPAC_KEY_IA, 0U, 1U },
                    { SWPAC_OP_AUTIZB, SWPAC_KEY_IB, 0U, 1U },
                    { SWPAC_OP_AUTDZA, SWPAC_KEY_DA, 1U, 1U },
                    { SWPAC_OP_AUTDZB, SWPAC_KEY_DB, 1U, 1U },
                    { SWPAC_OP_XPACI,  SWPAC_KEY_IA, 0U, 1U },
                    { SWPAC_OP_XPACD,  SWPAC_KEY_IA, 1U, 1U },
                };
                d.op       = (enum swpac_op)kDp1[opc].op;
                d.key      = kDp1[opc].key;
                d.is_data  = kDp1[opc].is_data;
                d.zero_mod = kDp1[opc].zero_mod;
            }
        }
        return d;
    }

    case 0xD6U: {
        // 2. RETAA/B, BRAAZ/BZ, BLRAAZ/BZ, ERETAA/B
        if (swpac_is_authenticated_return(insn)) {
            const int is_b = (insn >> 10) & 1U;
            d.op = is_b ? SWPAC_OP_RETAB : SWPAC_OP_RETAA;
            d.key = is_b ? SWPAC_KEY_IB : SWPAC_KEY_IA;
            d.rn = 30U;
            return d;
        }
        if (swpac_is_branch_zero_modifier(insn)) {
            uint32_t link = (insn >> 21) & 1U;
            uint32_t is_b = (insn >> 10) & 1U;
            d.op       = link ? (is_b ? SWPAC_OP_BLRABZ : SWPAC_OP_BLRAAZ)
                              : (is_b ? SWPAC_OP_BRABZ  : SWPAC_OP_BRAAZ);
            d.key      = is_b ? SWPAC_KEY_IB : SWPAC_KEY_IA;
            d.zero_mod = 1U;
            return d;
        }
        if (insn == 0xD69F0BFFU) { d.op = SWPAC_OP_ERETAA; d.key = SWPAC_KEY_IA; d.rm = 31U; d.priv_el1 = 1U; return d; }
        if (insn == 0xD69F0FFFU) { d.op = SWPAC_OP_ERETAB; d.key = SWPAC_KEY_IB; d.rm = 31U; d.priv_el1 = 1U; return d; }
        return d;
    }

    case 0xD7U: {
        // 3. BRAA/B, BLRAA/B
        if (swpac_is_branch_register_modifier(insn)) {
            uint32_t link = (insn >> 21) & 1U;
            uint32_t is_b = (insn >> 10) & 1U;
            d.op  = link ? (is_b ? SWPAC_OP_BLRAB : SWPAC_OP_BLRAA)
                         : (is_b ? SWPAC_OP_BRAB  : SWPAC_OP_BRAA);
            d.key = is_b ? SWPAC_KEY_IB : SWPAC_KEY_IA;
            d.rm  = (uint8_t)(insn & 0x1FU);
        }
        return d;
    }

    case 0xF8U: {
        // 4. LDRAA/LDRAB (0xF8200400 / 0xFF200400) & LDAPR64 (0xF8BFC000 / 0xFFFFFC00)
        if ((insn & 0xFF200400U) == 0xF8200400U) {
            uint32_t m    = (insn >> 23) & 1U;
            uint32_t s    = (insn >> 22) & 1U;
            uint32_t imm9 = (insn >> 12) & 0x1FFU;
            uint32_t w    = (insn >> 11) & 1U;
            uint32_t u10  = (s << 9) | imm9;
            int32_t  s10  = (u10 & 0x200U) ? (int32_t)(u10 | 0xFFFFFC00U) : (int32_t)u10;
            d.op        = m ? SWPAC_OP_LDRAB : SWPAC_OP_LDRAA;
            d.key       = m ? SWPAC_KEY_DB   : SWPAC_KEY_DA;
            d.is_data   = 1U;
            d.zero_mod  = 1U;
            d.writeback = (uint8_t)w;
            d.simm      = s10 * 8;
            return d;
        }
        if ((insn & 0xFFFFFC00U) == 0xF8BFC000U) {
            d.op   = SWPAC_OP_LDAPR64;
            d.aux0 = 8U;
        }
        return d;
    }

    case 0x38U:
    case 0x78U:
    case 0xB8U: {
        // 5. ARMv8.3 FEAT_LRCPC: LDAPRB (0x38BFC000), LDAPRH (0x78BFC000), LDAPR32 (0xB8BFC000)
        if ((insn & 0x3FFFFC00U) == 0x38BFC000U) {
            uint32_t sz = (insn >> 30) & 3U;
            d.aux0 = (uint8_t)(1U << sz);
            d.op   = (sz == 0U) ? SWPAC_OP_LDAPRB
                   : (sz == 1U) ? SWPAC_OP_LDAPRH
                                : SWPAC_OP_LDAPR32;
        }
        return d;
    }

    case 0x9AU: {
        // 6. Data-processing (2 source): PACGA Xd, Xn, Xm|SP -> 0x9AC03000 / mask 0xFFE0FC00
        if ((insn & 0xFFE0FC00U) == 0x9AC03000U) {
            d.op  = SWPAC_OP_PACGA;
            d.key = SWPAC_KEY_GA;
            d.rm  = (uint8_t)((insn >> 16) & 0x1FU);
        }
        return d;
    }

    // ---- Rare Tier: DIT/SSBS, FlagM, FJCVTZS, FCMA ----
    case 0xD5U: {
        if (insn == 0xD500401FU)                   { d.op = SWPAC_OP_CFINV;        return d; }
        if ((insn & 0xFFFFFFE0U) == 0xD53B42A0U)   { d.op = SWPAC_OP_MRS_DIT;      return d; }
        if ((insn & 0xFFFFFFE0U) == 0xD51B42A0U)   { d.op = SWPAC_OP_MSR_DIT_REG;  return d; }
        if ((insn & 0xFFFFF0FFU) == 0xD503405FU)   { d.op = SWPAC_OP_MSR_DIT_IMM;  d.aux0 = (uint8_t)((insn >> 8) & 0xFU); return d; }
        if ((insn & 0xFFFFFFE0U) == 0xD53B42C0U)   { d.op = SWPAC_OP_MRS_SSBS;     return d; }
        if ((insn & 0xFFFFFFE0U) == 0xD51B42C0U)   { d.op = SWPAC_OP_MSR_SSBS_REG; return d; }
        if ((insn & 0xFFFFF0FFU) == 0xD503403FU)   { d.op = SWPAC_OP_MSR_SSBS_IMM; d.aux0 = (uint8_t)((insn >> 8) & 0xFU); return d; }
        if (insn == 0xD50330FFU)                   { d.op = SWPAC_OP_SB;          return d; }
        return d;
    }

    case 0x1EU: {
        if ((insn & 0xFFFFFC00U) == 0x1E7E0000U) {
            d.op = SWPAC_OP_FJCVTZS;
        } else if ((insn & 0xFFBE7C00U) == 0x1E284000U) {
            d.op   = SWPAC_OP_FRINTTS;
            d.aux0 = (uint8_t)((insn >> 22) & 1U);    // 1 = D, 0 = S
            d.aux1 = (uint8_t)((insn >> 16) & 1U);    // 1 = FRINT64x, 0 = FRINT32x
            d.aux2 = (uint8_t)((insn >> 15) & 1U);    // 1 = X (current rounding mode), 0 = Z (toward zero)
        }
        return d;
    }

    case 0xBAU: {
        if ((insn & 0xFFE07C10U) == 0xBA000400U) {
            d.op   = SWPAC_OP_RMIF;
            d.aux0 = (uint8_t)((insn >> 15) & 0x3FU); // imm6 shift
            d.aux1 = (uint8_t)(insn & 0x0FU);         // 4-bit NZCV mask
        }
        return d;
    }

    case 0x3AU: {
        if ((insn & 0xFFFFFC1FU) == 0x3A00080DU) { d.op = SWPAC_OP_SETF8;  return d; }
        if ((insn & 0xFFFFFC1FU) == 0x3A00480DU) { d.op = SWPAC_OP_SETF16; return d; }
        return d;
    }

    case 0x2EU:
    case 0x6EU: {
        if ((insn & 0xBF20EC00U) == 0x2E00E400U) {
            uint8_t q  = (uint8_t)((insn >> 30) & 1U);
            uint8_t sz = (uint8_t)((insn >> 22) & 3U);
            if (sz >= 1U && !(q == 0U && sz == 3U)) {
                d.op   = SWPAC_OP_FCADD;
                d.rm   = (uint8_t)((insn >> 16) & 31U);
                d.aux0 = q;
                d.aux1 = sz;
                d.aux2 = ((insn >> 12) & 1U) ? 3U : 1U; // 0 -> 90 deg (1), 1 -> 270 deg (3)
            }
            return d;
        }
        if ((insn & 0xBF20E400U) == 0x2E00C400U) {
            uint8_t q  = (uint8_t)((insn >> 30) & 1U);
            uint8_t sz = (uint8_t)((insn >> 22) & 3U);
            if (sz >= 1U && !(q == 0U && sz == 3U)) {
                d.op   = SWPAC_OP_FCMLA_VEC;
                d.rm   = (uint8_t)((insn >> 16) & 31U);
                d.aux0 = q;
                d.aux1 = sz;
                d.aux2 = (uint8_t)((insn >> 11) & 3U); // 0=0, 1=90, 2=180, 3=270
            }
            return d;
        }
        return d;
    }

    case 0x2FU:
    case 0x6FU: {
        if ((insn & 0xBF009400U) == 0x2F001000U) {
            uint8_t q  = (uint8_t)((insn >> 30) & 1U);
            uint8_t sz = (uint8_t)((insn >> 22) & 3U);
            uint8_t l  = (uint8_t)((insn >> 21) & 1U);
            uint8_t m  = (uint8_t)((insn >> 20) & 1U);
            uint8_t h  = (uint8_t)((insn >> 11) & 1U);
            if (sz == 1U && (q == 1U || h == 0U)) {
                d.op   = SWPAC_OP_FCMLA_IDX;
                d.rm   = (uint8_t)((m << 4) | ((insn >> 16) & 0xFU));
                d.aux0 = q;
                d.aux1 = 1U; // FP16
                d.aux2 = (uint8_t)((insn >> 13) & 3U);
                d.aux3 = (uint8_t)((h << 1) | l);
            } else if (sz == 2U && q == 1U && l == 0U) {
                d.op   = SWPAC_OP_FCMLA_IDX;
                d.rm   = (uint8_t)((m << 4) | ((insn >> 16) & 0xFU));
                d.aux0 = 1U;
                d.aux1 = 2U; // FP32
                d.aux2 = (uint8_t)((insn >> 13) & 3U);
                d.aux3 = h;
            }
        }
        return d;
    }

    case 0xCEU: {
        // ARMv8.2 optional crypto: FEAT_SHA3 (EOR3, BCAX, RAX1, XAR) & FEAT_SHA512 (SHA512H/H2/SU0/SU1)
        if ((insn & 0xFFE08000U) == 0xCE000000U) {
            d.op   = SWPAC_OP_EOR3;
            d.rm   = (uint8_t)((insn >> 16) & 31U);
            d.aux0 = (uint8_t)((insn >> 10) & 31U); // Ra
            return d;
        }
        if ((insn & 0xFFE08000U) == 0xCE200000U) {
            d.op   = SWPAC_OP_BCAX;
            d.rm   = (uint8_t)((insn >> 16) & 31U);
            d.aux0 = (uint8_t)((insn >> 10) & 31U); // Ra
            return d;
        }
        if ((insn & 0xFFE00000U) == 0xCE800000U) {
            d.op   = SWPAC_OP_XAR;
            d.rm   = (uint8_t)((insn >> 16) & 31U);
            d.aux0 = (uint8_t)((insn >> 10) & 63U); // imm6 right-rotate
            return d;
        }
        if ((insn & 0xFFE0F000U) == 0xCE608000U) {
            uint32_t op2 = (insn >> 10) & 3U;
            d.rm = (uint8_t)((insn >> 16) & 31U);
            if (op2 == 3U)      d.op = SWPAC_OP_RAX1;
            else if (op2 == 0U) d.op = SWPAC_OP_SHA512H;
            else if (op2 == 1U) d.op = SWPAC_OP_SHA512H2;
            else                d.op = SWPAC_OP_SHA512SU1;
            return d;
        }
        if ((insn & 0xFFFFFC00U) == 0xCEC08000U) {
            d.op = SWPAC_OP_SHA512SU0;
            return d;
        }
        return d;
    }

    default:
        return d;
    }
}

// Whether `op` is a pure GPR/PC FEAT_PAuth instruction eligible for zero-copy canonical fast-path
// execution (PAC*/AUT*/XPAC*/BRAA*/BLRAA*/RETAA/B — never touches memory, FP, CPSR, or QARMA).
static inline int swpac_op_is_fast_canonical(enum swpac_op op) {
    return ((op >= SWPAC_OP_PACIA && op <= SWPAC_OP_XPACD) ||
            (op >= SWPAC_OP_BRAA  && op <= SWPAC_OP_RETAB)) ? 1 : 0;
}

// Whether `op` is a pure 128-bit NEON integer crypto op (FEAT_SHA3 / FEAT_SHA512 — touches only V0..V31 + PC).
static inline int swpac_op_is_neon_crypto(enum swpac_op op) {
    return (op >= SWPAC_OP_EOR3 && op <= SWPAC_OP_SHA512SU1) ? 1 : 0;
}

// Whether this decoded op is eligible for Tier 2 trap-once rewriting in canonical mode.
// Includes PAC*/AUT*/XPAC*/BRAA*/BLRAA*/RETAA/B/LDRAA/B + Track A FEAT_LRCPC (LDAPR* -> LDAR*)
// and PSTATE immediate MSR DIT/SSBS (-> NOP); strictly excludes ERETAA/B, PACGA, FJCVTZS,
// FCMA, FlagM, MRS/MSR register forms, and FEAT_SHA3/FEAT_SHA512.
static inline int swpac_op_patchable(enum swpac_op op) {
    switch (op) {
    case SWPAC_OP_NONE:
    case SWPAC_OP_ERETAA:
    case SWPAC_OP_ERETAB:
    case SWPAC_OP_FJCVTZS:
    case SWPAC_OP_FRINTTS:
    case SWPAC_OP_FCADD:
    case SWPAC_OP_FCMLA_VEC:
    case SWPAC_OP_FCMLA_IDX:
    case SWPAC_OP_CFINV:
    case SWPAC_OP_RMIF:
    case SWPAC_OP_SETF8:
    case SWPAC_OP_SETF16:
    case SWPAC_OP_MRS_DIT:
    case SWPAC_OP_MSR_DIT_REG:
    case SWPAC_OP_MRS_SSBS:
    case SWPAC_OP_MSR_SSBS_REG:
    case SWPAC_OP_EOR3:
    case SWPAC_OP_BCAX:
    case SWPAC_OP_RAX1:
    case SWPAC_OP_XAR:
    case SWPAC_OP_SHA512H:
    case SWPAC_OP_SHA512H2:
    case SWPAC_OP_SHA512SU0:
    case SWPAC_OP_SHA512SU1:
        return 0;
    default:
        return 1;
    }
}

// ---- Pointer Canonicalization / Stripping / Error Coding ----
static inline uint64_t swpac_va_mask(uint8_t va_bits) {
    if (va_bits < 32U || va_bits > 55U) va_bits = SWPAC_DEFAULT_VA_BITS;
    return (1ULL << va_bits) - 1ULL;
}

static inline uint64_t swpac_pac_bitmask(uint8_t is_data, uint8_t va_bits) {
    uint64_t va_m = swpac_va_mask(va_bits);
    uint64_t mid  = (~va_m) & 0x007FFFFFFFFFFFFFULL;
    return is_data ? mid : (mid | 0xFF00000000000000ULL);
}

static inline uint64_t swpac_strip_ptr(uint64_t ptr, uint8_t is_data, uint8_t va_bits) {
    uint64_t va_m   = swpac_va_mask(va_bits);
    uint64_t sign55 = (ptr >> 55) & 1ULL;
    uint64_t ext    = sign55 ? ~va_m : 0ULL;
    if (is_data) {
        return (ptr & 0xFF00000000000000ULL) | (ext & 0x00FFFFFFFFFFFFFFULL) | (ptr & va_m);
    }
    return ext | (ptr & va_m);
}

static inline int swpac_is_canonical(uint64_t ptr, uint8_t is_data, uint8_t va_bits) {
    return swpac_strip_ptr(ptr, is_data, va_bits) == ptr;
}

static inline uint64_t swpac_make_auth_error(uint64_t stripped, uint8_t is_b_key) {
    uint64_t sign55 = (stripped >> 55) & 1ULL;
    uint64_t err2   = is_b_key ? 2ULL : 1ULL;
    if (sign55) err2 ^= 3ULL;
    return (stripped & ~(3ULL << 53)) | (err2 << 53);
}

// ---- Software QARMA-64 (5-Round ARMv8.3-A ComputePAC) ----
static const uint8_t swpac_sbox_fwd[16] = {
    0xBU, 0x6U, 0x8U, 0xFU, 0xCU, 0x0U, 0x9U, 0xEU,
    0x3U, 0x7U, 0x4U, 0x5U, 0xDU, 0x2U, 0x1U, 0xAU,
};
static const uint8_t swpac_sbox_inv[16] = {
    0x5U, 0xEU, 0xDU, 0x8U, 0xAU, 0xBU, 0x1U, 0x9U,
    0x2U, 0x6U, 0xFU, 0x0U, 0x4U, 0xCU, 0x7U, 0x3U,
};
static const uint8_t swpac_cell_perm[16] = {
    0U, 11U, 6U, 13U, 10U, 1U, 12U, 7U, 5U, 14U, 3U, 8U, 15U, 4U, 9U, 2U,
};
static const uint8_t swpac_cell_inv_perm[16] = {
    0U, 5U, 15U, 10U, 13U, 8U, 2U, 7U, 11U, 14U, 4U, 1U, 6U, 3U, 9U, 12U,
};
static const uint8_t swpac_tweak_perm[16] = {
    6U, 5U, 14U, 15U, 0U, 1U, 2U, 3U, 7U, 12U, 13U, 4U, 8U, 9U, 10U, 11U,
};
static const uint64_t swpac_qarma_rc[5] = {
    0x0000000000000000ULL,
    0x13198A2E03707344ULL,
    0xA4093822299F31D0ULL,
    0x082EFA98EC4E6C89ULL,
    0x452821E638D01377ULL,
};
#define SWPAC_QARMA_ALPHA 0xC0AC29B7C97C50DDULL

static inline uint64_t swpac_sub_cells(uint64_t s, const uint8_t sbox[16]) {
    uint64_t out = 0ULL;
    for (unsigned i = 0U; i < 16U; ++i) {
        out |= ((uint64_t)sbox[(s >> (i * 4U)) & 0xFU]) << (i * 4U);
    }
    return out;
}

static inline uint64_t swpac_shuffle_cells(uint64_t s, const uint8_t perm[16]) {
    uint64_t out = 0ULL;
    for (unsigned i = 0U; i < 16U; ++i) {
        uint64_t nib = (s >> (perm[i] * 4U)) & 0xFU;
        out |= nib << (i * 4U);
    }
    return out;
}

static inline uint8_t swpac_rot4(uint8_t x, unsigned n) {
    return (uint8_t)(((x << n) | (x >> (4U - n))) & 0xFU);
}

static inline uint64_t swpac_mix_columns(uint64_t s) {
    uint64_t out = 0ULL;
    for (unsigned col = 0U; col < 4U; ++col) {
        uint8_t c0 = (uint8_t)((s >> ((col + 0U) * 4U)) & 0xFU);
        uint8_t c1 = (uint8_t)((s >> ((col + 4U) * 4U)) & 0xFU);
        uint8_t c2 = (uint8_t)((s >> ((col + 8U) * 4U)) & 0xFU);
        uint8_t c3 = (uint8_t)((s >> ((col + 12U) * 4U)) & 0xFU);
        uint8_t o0 = swpac_rot4(c1, 1U) ^ swpac_rot4(c2, 2U) ^ swpac_rot4(c3, 1U);
        uint8_t o1 = swpac_rot4(c0, 1U) ^ swpac_rot4(c2, 1U) ^ swpac_rot4(c3, 2U);
        uint8_t o2 = swpac_rot4(c0, 2U) ^ swpac_rot4(c1, 1U) ^ swpac_rot4(c3, 1U);
        uint8_t o3 = swpac_rot4(c0, 1U) ^ swpac_rot4(c1, 2U) ^ swpac_rot4(c2, 1U);
        out |= ((uint64_t)o0 << ((col + 0U) * 4U))
             | ((uint64_t)o1 << ((col + 4U) * 4U))
             | ((uint64_t)o2 << ((col + 8U) * 4U))
             | ((uint64_t)o3 << ((col + 12U) * 4U));
    }
    return out;
}

static inline uint64_t swpac_tweak_step(uint64_t t) {
    t = swpac_shuffle_cells(t, swpac_tweak_perm);
    static const uint8_t lfsr_cells[7] = { 0U, 1U, 3U, 4U, 8U, 11U, 13U };
    for (unsigned i = 0U; i < 7U; ++i) {
        unsigned shift = (unsigned)lfsr_cells[i] * 4U;
        uint8_t c = (uint8_t)((t >> shift) & 0xFU);
        uint8_t nb = (uint8_t)(((c ^ (c >> 1)) & 1U) << 3) | (c >> 1);
        t = (t & ~(0xFULL << shift)) | ((uint64_t)nb << shift);
    }
    return t;
}

static inline uint64_t swpac_tweak_inv_step(uint64_t t) {
    static const uint8_t lfsr_cells[7] = { 0U, 1U, 3U, 4U, 8U, 11U, 13U };
    for (unsigned i = 0U; i < 7U; ++i) {
        unsigned shift = (unsigned)lfsr_cells[i] * 4U;
        uint8_t c = (uint8_t)((t >> shift) & 0xFU);
        uint8_t ob = (uint8_t)(((c >> 3) ^ (c & 1U)) & 1U);
        uint8_t orig = (uint8_t)(((c << 1) & 0xEU) | ob);
        t = (t & ~(0xFULL << shift)) | ((uint64_t)orig << shift);
    }
    static const uint8_t tweak_inv_perm[16] = {
        4U, 5U, 6U, 7U, 11U, 1U, 0U, 8U, 12U, 13U, 14U, 15U, 9U, 10U, 2U, 3U,
    };
    return swpac_shuffle_cells(t, tweak_inv_perm);
}

static inline uint64_t swpac_qarma64(uint64_t data, uint64_t modifier, uint64_t key_lo, uint64_t key_hi) {
    uint64_t w0 = key_lo;
    uint64_t k0 = key_hi;
    uint64_t w1 = ((w0 >> 1) | (w0 << 63)) ^ (w0 >> 63);
    uint64_t k1 = k0;

    uint64_t s = data ^ w0;
    uint64_t t = modifier;

    for (unsigned r = 0U; r < 5U; ++r) {
        s ^= k0 ^ t ^ swpac_qarma_rc[r];
        if (r != 0U) {
            s = swpac_shuffle_cells(s, swpac_cell_perm);
            s = swpac_mix_columns(s);
        }
        s = swpac_sub_cells(s, swpac_sbox_fwd);
        t = swpac_tweak_step(t);
    }

    s ^= w1 ^ t;
    s = swpac_shuffle_cells(s, swpac_cell_perm);
    s = swpac_mix_columns(s);
    s ^= k1;
    s = swpac_shuffle_cells(s, swpac_cell_inv_perm);

    for (int r = 4; r >= 0; --r) {
        t = swpac_tweak_inv_step(t);
        s = swpac_sub_cells(s, swpac_sbox_inv);
        if (r != 0) {
            s = swpac_mix_columns(s);
            s = swpac_shuffle_cells(s, swpac_cell_inv_perm);
        }
        s ^= k0 ^ t ^ swpac_qarma_rc[r] ^ SWPAC_QARMA_ALPHA;
    }

    return s ^ w1;
}

// ---- Software Sign / Auth Primitives ----
struct swpac_key {
    uint64_t lo;
    uint64_t hi;
};

struct swpac_config {
    enum swpac_mode mode;
    uint8_t va_bits;
    struct swpac_key keys[SWPAC_KEY_COUNT];
};

static inline uint64_t swpac_add_pac(uint64_t ptr, uint64_t mod, enum swpac_key_id key_id,
                                     uint8_t is_data, const struct swpac_config *cfg) {
    uint8_t vb = (cfg && cfg->va_bits >= 32U && cfg->va_bits <= 55U) ? cfg->va_bits : SWPAC_DEFAULT_VA_BITS;
    if (!cfg || cfg->mode == SWPAC_MODE_CANONICAL) {
        return swpac_strip_ptr(ptr, is_data, vb);
    }
    uint64_t ext_ptr = swpac_strip_ptr(ptr, is_data, vb);
    uint64_t pac = swpac_qarma64(ext_ptr, mod, cfg->keys[key_id].lo, cfg->keys[key_id].hi);
    uint64_t pm = swpac_pac_bitmask(is_data, vb);
    if (ext_ptr != ptr) pac ^= (1ULL << 54);
    return (ext_ptr & ~pm) | (pac & pm);
}

static inline uint64_t swpac_auth_pac(uint64_t ptr, uint64_t mod, enum swpac_key_id key_id,
                                      uint8_t is_data, const struct swpac_config *cfg, int *out_ok) {
    uint8_t vb = (cfg && cfg->va_bits >= 32U && cfg->va_bits <= 55U) ? cfg->va_bits : SWPAC_DEFAULT_VA_BITS;
    uint64_t stripped = swpac_strip_ptr(ptr, is_data, vb);
    if (!cfg || cfg->mode == SWPAC_MODE_CANONICAL) {
        if (out_ok) *out_ok = 1;
        return stripped;
    }
    uint64_t pac = swpac_qarma64(stripped, mod, cfg->keys[key_id].lo, cfg->keys[key_id].hi);
    uint64_t pm = swpac_pac_bitmask(is_data, vb);
    if ((ptr & pm) == (pac & pm)) {
        if (out_ok) *out_ok = 1;
        return stripped;
    }
    if (out_ok) *out_ok = 0;
    uint8_t is_b = (key_id == SWPAC_KEY_IB || key_id == SWPAC_KEY_DB) ? 1U : 0U;
    return swpac_make_auth_error(stripped, is_b);
}

// ---- Pure-Integer Bit-Exact IEEE-754 Soft-Float Engine (ZERO FPU/SIMD instructions in EL1!) ----
#define SWPAC_F64_QNAN  0x7FF8000000000000ULL
#define SWPAC_F64_INF   0x7FF0000000000000ULL
#define SWPAC_F32_QNAN  0x7FC00000U
#define SWPAC_F16_QNAN  0x7E00U

static inline uint64_t swpac_f64_neg(uint64_t a) {
    return a ^ (1ULL << 63);
}

static inline int swpac_f64_is_nan(uint64_t a) {
    return ((a & 0x7FF0000000000000ULL) == SWPAC_F64_INF) && ((a & 0x000FFFFFFFFFFFFFULL) != 0ULL);
}

static inline uint64_t swpac_f64_pack_rne(uint32_t sign, int32_t exp, uint64_t sig56) {
    // sig56 has implicit 1 at bit 55, bits [54:3] = 52 frac bits, bits [2:0] = G,R,S.
    if (sig56 == 0ULL) return ((uint64_t)sign << 63);
    while (sig56 >= (1ULL << 56)) {
        uint64_t sticky = sig56 & 1ULL;
        sig56 = (sig56 >> 1) | sticky;
        exp++;
    }
    while ((sig56 & (1ULL << 55)) == 0ULL) {
        sig56 <<= 1;
        exp--;
    }
    if (exp <= 0) {
        int32_t shift = 1 - exp;
        if (shift >= 57) {
            return ((uint64_t)sign << 63);
        }
        uint64_t mask = (1ULL << shift) - 1ULL;
        uint64_t sticky = (sig56 & mask) ? 1ULL : 0ULL;
        sig56 = (sig56 >> shift) | sticky;
        exp = 0;
    }
    uint64_t grs = sig56 & 7ULL;
    uint64_t mant = sig56 >> 3;
    if (grs > 4ULL || (grs == 4ULL && (mant & 1ULL))) {
        mant++;
        if (exp == 0 && (mant & (1ULL << 52))) {
            exp = 1;
        } else if (mant >= (1ULL << 53)) {
            mant >>= 1;
            exp++;
        }
    }
    if (exp >= 2047) {
        return ((uint64_t)sign << 63) | SWPAC_F64_INF;
    }
    return ((uint64_t)sign << 63) | ((uint64_t)(uint32_t)exp << 52) | (mant & 0x000FFFFFFFFFFFFFULL);
}

static inline void swpac_f64_unpack(uint64_t a, uint32_t *sign, int32_t *exp, uint64_t *sig53) {
    *sign = (uint32_t)(a >> 63);
    int32_t raw_e = (int32_t)((a >> 52) & 0x7FFU);
    uint64_t f = a & 0x000FFFFFFFFFFFFFULL;
    if (raw_e == 0) {
        if (f == 0ULL) { *exp = 0; *sig53 = 0ULL; return; }
        int32_t e = 1;
        while ((f & (1ULL << 52)) == 0ULL) { f <<= 1; e--; }
        *exp = e;
        *sig53 = f;
    } else {
        *exp = raw_e;
        *sig53 = (1ULL << 52) | f;
    }
}

static inline uint64_t swpac_f64_add(uint64_t a, uint64_t b) {
    if (swpac_f64_is_nan(a) || swpac_f64_is_nan(b)) return SWPAC_F64_QNAN;
    uint32_t sa = (uint32_t)(a >> 63), sb = (uint32_t)(b >> 63);
    uint32_t ea_r = (uint32_t)((a >> 52) & 0x7FFU), eb_r = (uint32_t)((b >> 52) & 0x7FFU);
    if (ea_r == 0x7FFU && eb_r == 0x7FFU) return (sa == sb) ? a : SWPAC_F64_QNAN;
    if (ea_r == 0x7FFU) return a;
    if (eb_r == 0x7FFU) return b;

    int32_t ea, eb;
    uint64_t ma, mb;
    swpac_f64_unpack(a, &sa, &ea, &ma);
    swpac_f64_unpack(b, &sb, &eb, &mb);
    if (ma == 0ULL && mb == 0ULL) return ((uint64_t)(sa & sb) << 63); // -0 + -0 = -0, else +0
    if (ma == 0ULL) return b;
    if (mb == 0ULL) return a;

    // Ensure |a| >= |b|
    if (ea < eb || (ea == eb && ma < mb)) {
        int32_t te = ea; ea = eb; eb = te;
        uint64_t tm = ma; ma = mb; mb = tm;
        uint32_t ts = sa; sa = sb; sb = ts;
    }

    uint64_t s1 = ma << 3;
    uint64_t s2 = mb << 3;
    int32_t diff = ea - eb;
    if (diff >= 57) {
        s2 = (s2 != 0ULL) ? 1ULL : 0ULL;
    } else if (diff > 0) {
        uint64_t mask = (1ULL << diff) - 1ULL;
        uint64_t sticky = (s2 & mask) ? 1ULL : 0ULL;
        s2 = (s2 >> diff) | sticky;
    }

    if (sa == sb) {
        return swpac_f64_pack_rne(sa, ea, s1 + s2);
    }
    uint64_t res = s1 - s2;
    if (res == 0ULL) return 0ULL; // +0.0 on exact cancellation in RNE
    return swpac_f64_pack_rne(sa, ea, res);
}

static inline uint64_t swpac_f64_mul(uint64_t a, uint64_t b) {
    if (swpac_f64_is_nan(a) || swpac_f64_is_nan(b)) return SWPAC_F64_QNAN;
    uint32_t sa = (uint32_t)(a >> 63), sb = (uint32_t)(b >> 63);
    uint32_t sres = sa ^ sb;
    uint32_t ea_r = (uint32_t)((a >> 52) & 0x7FFU), eb_r = (uint32_t)((b >> 52) & 0x7FFU);
    uint64_t fa = a & 0x000FFFFFFFFFFFFFULL, fb = b & 0x000FFFFFFFFFFFFFULL;
    int a_zero = (ea_r == 0U && fa == 0ULL), b_zero = (eb_r == 0U && fb == 0ULL);
    if ((ea_r == 0x7FFU && b_zero) || (eb_r == 0x7FFU && a_zero)) return SWPAC_F64_QNAN;
    if (ea_r == 0x7FFU || eb_r == 0x7FFU) return ((uint64_t)sres << 63) | SWPAC_F64_INF;
    if (a_zero || b_zero) return ((uint64_t)sres << 63);

    int32_t ea, eb;
    uint64_t ma, mb;
    swpac_f64_unpack(a, &sa, &ea, &ma);
    swpac_f64_unpack(b, &sb, &eb, &mb);

    // Exact 64x64 -> 128-bit product using portable 32-bit halves (no __uint128_t extension needed).
    uint64_t a_lo = ma & 0xFFFFFFFFULL, a_hi = ma >> 32;
    uint64_t b_lo = mb & 0xFFFFFFFFULL, b_hi = mb >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);

    // Product of two 53-bit numbers (bit 52 set) has top bit at bit 104 or 105 (hi bit 40 or 41).
    int32_t exp = ea + eb - 1023;
    uint64_t sig56;
    if (hi & (1ULL << 41)) {
        // Shift right by 50 bits -> 56-bit value with bit 55 set.
        uint64_t sticky = (lo & ((1ULL << 50) - 1ULL)) ? 1ULL : 0ULL;
        sig56 = (hi << 14) | (lo >> 50) | sticky;
        exp++;
    } else {
        // Shift right by 49 bits -> 56-bit value with bit 55 set.
        uint64_t sticky = (lo & ((1ULL << 49) - 1ULL)) ? 1ULL : 0ULL;
        sig56 = (hi << 15) | (lo >> 49) | sticky;
    }
    return swpac_f64_pack_rne(sres, exp, sig56);
}

static inline uint64_t swpac_f64_fma(uint64_t acc, uint64_t a, uint64_t b) {
    return swpac_f64_add(acc, swpac_f64_mul(a, b));
}

static inline uint64_t swpac_f32_to_f64(uint32_t f) {
    uint32_t s = f >> 31;
    uint32_t e = (f >> 23) & 0xFFU;
    uint32_t m = f & 0x7FFFFFU;
    if (e == 0xFFU) return (m != 0U) ? SWPAC_F64_QNAN : (((uint64_t)s << 63) | SWPAC_F64_INF);
    if (e == 0U) {
        if (m == 0U) return ((uint64_t)s << 63);
        int32_t exp = 1023 - 126;
        while ((m & 0x800000U) == 0U) { m <<= 1; exp--; }
        return ((uint64_t)s << 63) | ((uint64_t)(uint32_t)exp << 52) | ((uint64_t)(m & 0x7FFFFFU) << 29);
    }
    return ((uint64_t)s << 63) | ((uint64_t)(e + (1023U - 127U)) << 52) | ((uint64_t)m << 29);
}

static inline uint32_t swpac_f64_to_f32(uint64_t d) {
    if (swpac_f64_is_nan(d)) return SWPAC_F32_QNAN;
    uint32_t s = (uint32_t)(d >> 63);
    int32_t e = (int32_t)((d >> 52) & 0x7FFU);
    uint64_t m = d & 0x000FFFFFFFFFFFFFULL;
    if (e == 2047) return (s << 31) | 0x7F800000U;
    if (e == 0) return (s << 31); // f64 subnormals underflow to f32 +/-0
    int32_t e32 = e - 1023 + 127;
    uint64_t sig26 = ((1ULL << 52) | m) >> 26; // bit 26 set, [25:3]=23 frac, [2:0]=GRS
    if (((1ULL << 52) | m) & ((1ULL << 26) - 1ULL)) sig26 |= 1ULL;
    if (e32 <= 0) {
        int32_t sh = 1 - e32;
        if (sh >= 28) return (s << 31);
        uint64_t st = (sig26 & ((1ULL << sh) - 1ULL)) ? 1ULL : 0ULL;
        sig26 = (sig26 >> sh) | st;
        e32 = 0;
    }
    uint64_t grs = sig26 & 7ULL;
    uint32_t mant = (uint32_t)(sig26 >> 3);
    if (grs > 4ULL || (grs == 4ULL && (mant & 1U))) {
        mant++;
        if (e32 == 0 && (mant & (1U << 23))) e32 = 1;
        else if (mant >= (1U << 24)) { mant >>= 1; e32++; }
    }
    if (e32 >= 255) return (s << 31) | 0x7F800000U;
    return (s << 31) | ((uint32_t)e32 << 23) | (mant & 0x7FFFFFU);
}

static inline uint64_t swpac_f16_to_f64(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15);
    uint32_t e = (uint32_t)((h >> 10) & 0x1FU);
    uint32_t m = (uint32_t)(h & 0x3FFU);
    if (e == 31U) return (m != 0U) ? SWPAC_F64_QNAN : (((uint64_t)s << 63) | SWPAC_F64_INF);
    if (e == 0U) {
        if (m == 0U) return ((uint64_t)s << 63);
        int32_t exp = 1023 - 14;
        while ((m & 0x400U) == 0U) { m <<= 1; exp--; }
        return ((uint64_t)s << 63) | ((uint64_t)(uint32_t)exp << 52) | ((uint64_t)(m & 0x3FFU) << 42);
    }
    return ((uint64_t)s << 63) | ((uint64_t)(e + (1023U - 15U)) << 52) | ((uint64_t)m << 42);
}

static inline uint16_t swpac_f64_to_f16(uint64_t d) {
    if (swpac_f64_is_nan(d)) return SWPAC_F16_QNAN;
    uint32_t s = (uint32_t)(d >> 63);
    int32_t e = (int32_t)((d >> 52) & 0x7FFU);
    uint64_t m = d & 0x000FFFFFFFFFFFFFULL;
    if (e == 2047) return (uint16_t)((s << 15) | 0x7C00U);
    if (e == 0) return (uint16_t)(s << 15);
    int32_t e16 = e - 1023 + 15;
    uint64_t sig13 = ((1ULL << 52) | m) >> 39; // bit 13 set, [12:3]=10 frac, [2:0]=GRS
    if (((1ULL << 52) | m) & ((1ULL << 39) - 1ULL)) sig13 |= 1ULL;
    if (e16 <= 0) {
        int32_t sh = 1 - e16;
        if (sh >= 15) return (uint16_t)(s << 15);
        uint64_t st = (sig13 & ((1ULL << sh) - 1ULL)) ? 1ULL : 0ULL;
        sig13 = (sig13 >> sh) | st;
        e16 = 0;
    }
    uint64_t grs = sig13 & 7ULL;
    uint32_t mant = (uint32_t)(sig13 >> 3);
    if (grs > 4ULL || (grs == 4ULL && (mant & 1U))) {
        mant++;
        if (e16 == 0 && (mant & (1U << 10))) e16 = 1;
        else if (mant >= (1U << 11)) { mant >>= 1; e16++; }
    }
    if (e16 >= 31) return (uint16_t)((s << 15) | 0x7C00U);
    return (uint16_t)((s << 15) | ((uint32_t)e16 << 10) | (mant & 0x3FFU));
}

// ---- Pure-Integer Bit-Exact IEEE-754 FJCVTZS (ARM DDI 0487 FPToFixedJS) ----
static inline void swpac_fjcvtzs(uint64_t dn_bits, uint32_t *out_w, uint32_t *out_z) {
    uint32_t sign = (uint32_t)(dn_bits >> 63);
    uint32_t raw_exp = (uint32_t)((dn_bits >> 52) & 0x7FFU);
    uint64_t frac = dn_bits & 0x000FFFFFFFFFFFFFULL;

    if (raw_exp == 0x7FFU) { *out_w = 0U; *out_z = 0U; return; }
    if (raw_exp == 0U) { *out_w = 0U; *out_z = (dn_bits == 0ULL) ? 1U : 0U; return; }

    int32_t exp = (int32_t)raw_exp - 1023;
    if (exp < 0 || exp >= 84) { *out_w = 0U; *out_z = 0U; return; }

    uint64_t sig = (1ULL << 52) | frac;
    uint64_t mag64;
    int has_frac = 0;
    if (exp < 52) {
        unsigned rshift = (unsigned)(52 - exp);
        mag64 = sig >> rshift;
        has_frac = ((sig & ((1ULL << rshift) - 1ULL)) != 0ULL) ? 1 : 0;
    } else {
        unsigned lshift = (unsigned)(exp - 52);
        mag64 = sig << lshift;
    }

    uint32_t mag32 = (uint32_t)(mag64 & 0xFFFFFFFFULL);
    uint32_t res32 = sign ? (uint32_t)(0U - mag32) : mag32;
    int in_range = (!sign) ? (exp < 31) : ((exp < 31) || (exp == 31 && frac == 0ULL));

    *out_w = res32;
    *out_z = (!has_frac && in_range) ? 1U : 0U;
}

// ---- Pure-Integer FRINT32Z/X and FRINT64Z/X on a double (ARM DDI 0487 FPRoundIntN) ----
// NaN, infinity and results outside the signed 32- or 64-bit range give the most negative integer of that size. Zero results keep
// the sign. X rounds to nearest, ties to even: the mode every macOS process starts with; another FPCR.RMode is not honoured.
// FPSR's cumulative flags are not set, as in the rest of this file.
static inline uint64_t swpac_frintts(uint64_t bits, unsigned to64, unsigned nearest) {
    const uint64_t sign = bits & 0x8000000000000000ULL;
    const uint64_t lowest = to64 ? 0xC3E0000000000000ULL : 0xC1E0000000000000ULL;   // -2^63, -2^31
    const int32_t top = to64 ? 63 : 31;
    const int32_t exp = (int32_t)((bits >> 52) & 0x7FFU) - 1023;
    uint64_t mag = bits ^ sign;
    if (exp >= top) return (sign && mag == (lowest & ~0x8000000000000000ULL)) ? bits : lowest;
    if (exp < 0) return (nearest && mag > 0x3FE0000000000000ULL) ? (sign | 0x3FF0000000000000ULL) : sign;
    if (exp < 52) {
        const uint64_t unit = 1ULL << (52 - exp), low = mag & (unit - 1ULL);
        mag -= low;
        // Adding one unit carries into the exponent correctly when the mantissa overflows. For exp 0 the integer's lowest bit is the
        // implicit one, so 1.5 is odd and rounds up.
        const unsigned odd = exp == 0 ? 1U : (unsigned)((mag & unit) != 0ULL);
        if (nearest && (low > unit / 2U || (low == unit / 2U && odd))) mag += unit;
        if ((int32_t)(mag >> 52) - 1023 >= top && !(sign && mag == (lowest & ~0x8000000000000000ULL))) return lowest;
    }
    return sign | mag;
}

// ---- Pure-Integer Vector Element Helpers for FEAT_FCMA (FCADD / FCMLA) ----
static inline uint64_t swpac_vec_get_f64(const uint64_t v[2], uint8_t sz, unsigned idx) {
    if (sz == 1U) {
        uint64_t w = v[idx >> 2];
        uint16_t h = (uint16_t)((w >> ((idx & 3U) * 16U)) & 0xFFFFU);
        return swpac_f16_to_f64(h);
    }
    if (sz == 2U) {
        uint64_t w = v[idx >> 1];
        uint32_t s = (uint32_t)((w >> ((idx & 1U) * 32U)) & 0xFFFFFFFFU);
        return swpac_f32_to_f64(s);
    }
    return v[idx & 1U];
}

static inline void swpac_vec_set_f64(uint64_t v[2], uint8_t sz, unsigned idx, uint64_t d) {
    if (sz == 1U) {
        unsigned sh = (idx & 3U) * 16U;
        v[idx >> 2] = (v[idx >> 2] & ~(0xFFFFULL << sh)) | ((uint64_t)swpac_f64_to_f16(d) << sh);
    } else if (sz == 2U) {
        unsigned sh = (idx & 1U) * 32U;
        v[idx >> 1] = (v[idx >> 1] & ~(0xFFFFFFFFULL << sh)) | ((uint64_t)swpac_f64_to_f32(d) << sh);
    } else {
        v[idx & 1U] = d;
    }
}

static inline void swpac_exec_fcadd(uint64_t vd[2], const uint64_t vn[2], const uint64_t vm[2],
                                    uint8_t q, uint8_t sz, uint8_t rot) {
    unsigned total_bits = q ? 128U : 64U;
    unsigned esize = (sz == 1U) ? 16U : (sz == 2U ? 32U : 64U);
    unsigned pairs = total_bits / (2U * esize);
    uint64_t out[2] = { 0ULL, 0ULL };
    for (unsigned e = 0U; e < pairs; ++e) {
        uint64_t nr = swpac_vec_get_f64(vn, sz, 2U * e);
        uint64_t ni = swpac_vec_get_f64(vn, sz, 2U * e + 1U);
        uint64_t mr = swpac_vec_get_f64(vm, sz, 2U * e);
        uint64_t mi = swpac_vec_get_f64(vm, sz, 2U * e + 1U);
        uint64_t rr, ri;
        if (rot == 1U) { // 90 deg: (nr - mi, ni + mr)
            rr = swpac_f64_add(nr, swpac_f64_neg(mi));
            ri = swpac_f64_add(ni, mr);
        } else {         // 270 deg: (nr + mi, ni - mr)
            rr = swpac_f64_add(nr, mi);
            ri = swpac_f64_add(ni, swpac_f64_neg(mr));
        }
        swpac_vec_set_f64(out, sz, 2U * e, rr);
        swpac_vec_set_f64(out, sz, 2U * e + 1U, ri);
    }
    vd[0] = out[0];
    vd[1] = q ? out[1] : 0ULL;
}

static inline void swpac_exec_fcmla(uint64_t vd[2], const uint64_t vn[2], const uint64_t vm[2],
                                    uint8_t q, uint8_t sz, uint8_t rot, int indexed, uint8_t elem_idx) {
    unsigned total_bits = q ? 128U : 64U;
    unsigned esize = (sz == 1U) ? 16U : (sz == 2U ? 32U : 64U);
    unsigned pairs = total_bits / (2U * esize);
    uint64_t out[2] = { 0ULL, 0ULL };
    for (unsigned e = 0U; e < pairs; ++e) {
        uint64_t dr = swpac_vec_get_f64(vd, sz, 2U * e);
        uint64_t di = swpac_vec_get_f64(vd, sz, 2U * e + 1U);
        uint64_t nr = swpac_vec_get_f64(vn, sz, 2U * e);
        uint64_t ni = swpac_vec_get_f64(vn, sz, 2U * e + 1U);
        unsigned mpair = indexed ? (unsigned)elem_idx : e;
        uint64_t mr = swpac_vec_get_f64(vm, sz, 2U * mpair);
        uint64_t mi = swpac_vec_get_f64(vm, sz, 2U * mpair + 1U);
        uint64_t rr, ri;
        switch (rot & 3U) {
        case 0U: // 0 deg
            rr = swpac_f64_fma(dr, nr, mr);
            ri = swpac_f64_fma(di, nr, mi);
            break;
        case 1U: // 90 deg
            rr = swpac_f64_fma(dr, swpac_f64_neg(ni), mi);
            ri = swpac_f64_fma(di, ni, mr);
            break;
        case 2U: // 180 deg
            rr = swpac_f64_fma(dr, swpac_f64_neg(nr), mr);
            ri = swpac_f64_fma(di, swpac_f64_neg(nr), mi);
            break;
        default: // 270 deg
            rr = swpac_f64_fma(dr, ni, mi);
            ri = swpac_f64_fma(di, swpac_f64_neg(ni), mr);
            break;
        }
        swpac_vec_set_f64(out, sz, 2U * e, rr);
        swpac_vec_set_f64(out, sz, 2U * e + 1U, ri);
    }
    vd[0] = out[0];
    vd[1] = q ? out[1] : 0ULL;
}

// ---- Pure-Integer FEAT_SHA3 (EOR3/BCAX/RAX1/XAR) & FEAT_SHA512 (SHA512H/H2/SU0/SU1) Helpers ----
static inline uint64_t swpac_ror64(uint64_t x, unsigned n) {
    n &= 63U;
    return (n == 0U) ? x : ((x >> n) | (x << (64U - n)));
}

static inline uint64_t swpac_rol64(uint64_t x, unsigned n) {
    n &= 63U;
    return (n == 0U) ? x : ((x << n) | (x >> (64U - n)));
}

static inline uint64_t swpac_sha512_s0(uint64_t x) {
    return swpac_ror64(x, 1U) ^ swpac_ror64(x, 8U) ^ (x >> 7);
}
static inline uint64_t swpac_sha512_s1(uint64_t x) {
    return swpac_ror64(x, 19U) ^ swpac_ror64(x, 61U) ^ (x >> 6);
}
static inline uint64_t swpac_sha512_S0(uint64_t x) {
    return swpac_ror64(x, 28U) ^ swpac_ror64(x, 34U) ^ swpac_ror64(x, 39U);
}
static inline uint64_t swpac_sha512_S1(uint64_t x) {
    return swpac_ror64(x, 14U) ^ swpac_ror64(x, 18U) ^ swpac_ror64(x, 41U);
}
static inline uint64_t swpac_sha512_ch(uint64_t e, uint64_t f, uint64_t g) {
    return (e & f) ^ ((~e) & g);
}
static inline uint64_t swpac_sha512_maj(uint64_t a, uint64_t b, uint64_t c) {
    return (a & b) ^ (a & c) ^ (b & c);
}

// Direct in-place pure-integer execution of FEAT_SHA3 / FEAT_SHA512 directly on saved Q0..Q31 array.
// Returns 1 on success, 0 if `d->op` is not a NEON crypto op.
static inline int swpac_exec_neon_crypto_direct(uint64_t q[32][2], const struct swpac_decoded *d) {
    if (!q || !d) return 0;
    uint8_t rd = d->rd & 31U;
    uint8_t rn = d->rn & 31U;
    uint8_t rm = d->rm & 31U;
    uint64_t out[2];
    switch (d->op) {
    case SWPAC_OP_EOR3: {
        uint8_t ra = d->aux0 & 31U;
        out[0] = q[rn][0] ^ q[rm][0] ^ q[ra][0];
        out[1] = q[rn][1] ^ q[rm][1] ^ q[ra][1];
        break;
    }
    case SWPAC_OP_BCAX: {
        uint8_t ra = d->aux0 & 31U;
        out[0] = q[rn][0] ^ (q[rm][0] & ~q[ra][0]);
        out[1] = q[rn][1] ^ (q[rm][1] & ~q[ra][1]);
        break;
    }
    case SWPAC_OP_RAX1:
        out[0] = q[rn][0] ^ swpac_rol64(q[rm][0], 1U);
        out[1] = q[rn][1] ^ swpac_rol64(q[rm][1], 1U);
        break;
    case SWPAC_OP_XAR:
        out[0] = swpac_ror64(q[rn][0] ^ q[rm][0], d->aux0);
        out[1] = swpac_ror64(q[rn][1] ^ q[rm][1], d->aux0);
        break;
    case SWPAC_OP_SHA512H: {
        uint64_t x0 = q[rd][0], x1 = q[rd][1];
        uint64_t y0 = q[rn][0], y1 = q[rn][1];
        uint64_t w0 = q[rm][0], w1 = q[rm][1];
        uint64_t v1 = x1 + swpac_sha512_S1(w1) + swpac_sha512_ch(w1, y0, y1);
        uint64_t e1 = v1 + w0;
        uint64_t v0 = x0 + swpac_sha512_S1(e1) + swpac_sha512_ch(e1, w1, y0);
        out[0] = v0;
        out[1] = v1;
        break;
    }
    case SWPAC_OP_SHA512H2: {
        uint64_t x0 = q[rd][0], x1 = q[rd][1];
        uint64_t y0 = q[rn][0];
        uint64_t w0 = q[rm][0], w1 = q[rm][1];
        uint64_t v1 = x1 + swpac_sha512_S0(w0) + swpac_sha512_maj(w0, w1, y0);
        uint64_t v0 = x0 + swpac_sha512_S0(v1) + swpac_sha512_maj(v1, w0, w1);
        out[0] = v0;
        out[1] = v1;
        break;
    }
    case SWPAC_OP_SHA512SU0: {
        uint64_t x0 = q[rd][0], x1 = q[rd][1];
        uint64_t y0 = q[rn][0];
        out[0] = x0 + swpac_sha512_s0(x1);
        out[1] = x1 + swpac_sha512_s0(y0);
        break;
    }
    case SWPAC_OP_SHA512SU1: {
        uint64_t x0 = q[rd][0], x1 = q[rd][1];
        uint64_t y0 = q[rn][0], y1 = q[rn][1];
        uint64_t w0 = q[rm][0], w1 = q[rm][1];
        out[0] = x0 + swpac_sha512_s1(y0) + w0;
        out[1] = x1 + swpac_sha512_s1(y1) + w1;
        break;
    }
    default:
        return 0;
    }
    q[rd][0] = out[0];
    q[rd][1] = out[1];
    return 1;
}

// ---- Architectural CPU State & Full Emulator ----
struct swpac_cpu_state {
    uint64_t x[31];     // X0..X30 (X30 = LR)
    uint64_t sp;        // SP_EL0 or SP_EL1
    uint64_t pc;        // ELR_EL1
    uint32_t cpsr;      // SPSR_EL1 (NZCV + DIT bit 24 + SSBS bit 12)
    uint8_t  is_el1;    // 0 = EL0, 1 = EL1
    uint64_t elr_nested;// For EL1 ERETAA/ERETAB emulation target (saved ELR)
};

struct swpac_mem_ops {
    void *ctx;
    int (*read64)(void *ctx, uint64_t addr, uint64_t *out_val);
    int (*read_fp64)(void *ctx, uint8_t vreg, uint64_t *out_dn_bits);
    int (*read_mem)(void *ctx, uint64_t addr, uint8_t size_bytes, uint64_t *out_val);
    int (*read_vec128)(void *ctx, uint8_t vreg, uint64_t out_q[2]);
    int (*write_vec128)(void *ctx, uint8_t vreg, const uint64_t in_q[2]);
};

enum swpac_exec_status {
    SWPAC_RES_UNHANDLED = 0,
    SWPAC_RES_OK        = 1,
    SWPAC_RES_MEM_FAULT = 2,
    SWPAC_RES_FP_FAULT  = 3,
};

struct swpac_exec_result {
    enum swpac_exec_status status;
    enum swpac_op op;
    uint64_t fault_addr;
    uint8_t auth_ok;
    uint8_t can_tier2_patch;
    uint8_t is_eret;
};

static inline uint64_t swpac_read_gpr_xzr(const struct swpac_cpu_state *st, uint8_t reg) {
    return (reg < 31U) ? st->x[reg] : 0ULL;
}
static inline uint64_t swpac_read_gpr_sp(const struct swpac_cpu_state *st, uint8_t reg) {
    return (reg < 31U) ? st->x[reg] : st->sp;
}
static inline void swpac_write_gpr_xzr(struct swpac_cpu_state *st, uint8_t reg, uint64_t val) {
    if (reg < 31U) st->x[reg] = val;
}
static inline void swpac_write_gpr_sp(struct swpac_cpu_state *st, uint8_t reg, uint64_t val) {
    if (reg < 31U) st->x[reg] = val; else st->sp = val;
}

// Ultra-fast canonical-mode execution for pure GPR/PC FEAT_PAuth ops (zero QARMA/memory/FP overhead).
// Returns 1 if handled (st updated), 0 if caller must fall back to `swpac_emulate_decoded`.
static inline int swpac_emulate_canonical_fast(struct swpac_cpu_state *st,
                                               const struct swpac_decoded *dec,
                                               uint8_t va_bits) {
    if (!st || !dec) return 0;
    enum swpac_op op = dec->op;
    if (op >= SWPAC_OP_PACIA && op <= SWPAC_OP_XPACD) {
        if (dec->rd < 31U) {
            st->x[dec->rd] = swpac_strip_ptr(st->x[dec->rd], dec->is_data, va_bits);
        }
        st->pc += 4ULL;
        return 1;
    }
    if (op == SWPAC_OP_RETAA || op == SWPAC_OP_RETAB) {
        st->pc = swpac_strip_ptr(st->x[30], 0U, va_bits);
        return 1;
    }
    if (op >= SWPAC_OP_BRAA && op <= SWPAC_OP_BRABZ) {
        uint64_t target = swpac_read_gpr_xzr(st, dec->rn);
        st->pc = swpac_strip_ptr(target, 0U, va_bits);
        return 1;
    }
    if (op >= SWPAC_OP_BLRAA && op <= SWPAC_OP_BLRABZ) {
        uint64_t target  = swpac_read_gpr_xzr(st, dec->rn);
        uint64_t next_lr = st->pc + 4ULL;
        st->x[30] = next_lr;
        st->pc    = swpac_strip_ptr(target, 0U, va_bits);
        return 1;
    }
    return 0;
}

static inline void swpac_emulate_decoded(struct swpac_cpu_state *st,
                                         const struct swpac_decoded *dec,
                                         const struct swpac_config *cfg,
                                         const struct swpac_mem_ops *mem,
                                         struct swpac_exec_result *res) {
    res->status          = SWPAC_RES_UNHANDLED;
    res->op              = dec ? dec->op : SWPAC_OP_NONE;
    res->fault_addr      = 0ULL;
    res->auth_ok         = 1U;
    res->can_tier2_patch = 0U;
    res->is_eret         = 0U;

    if (!st || !dec || dec->op == SWPAC_OP_NONE) return;
    struct swpac_decoded d = *dec;
    if (d.priv_el1 && !st->is_el1) return;

    uint8_t vb = (cfg && cfg->va_bits >= 32U && cfg->va_bits <= 55U) ? cfg->va_bits : SWPAC_DEFAULT_VA_BITS;
    int canonical = (!cfg || cfg->mode == SWPAC_MODE_CANONICAL);
    if (canonical && swpac_emulate_canonical_fast(st, &d, vb)) {
        res->can_tier2_patch = 1U;
        res->status          = SWPAC_RES_OK;
        return;
    }
    res->can_tier2_patch = (canonical && swpac_op_patchable(d.op)) ? 1U : 0U;

    int ok = 1;
    switch (d.op) {
    case SWPAC_OP_PACIA:
    case SWPAC_OP_PACIB:
    case SWPAC_OP_PACDA:
    case SWPAC_OP_PACDB:
    case SWPAC_OP_PACIZA:
    case SWPAC_OP_PACIZB:
    case SWPAC_OP_PACDZA:
    case SWPAC_OP_PACDZB: {
        uint64_t ptr = swpac_read_gpr_xzr(st, d.rd);
        uint64_t mod = d.zero_mod ? 0ULL : swpac_read_gpr_sp(st, d.rn);
        uint64_t out = swpac_add_pac(ptr, mod, (enum swpac_key_id)d.key, d.is_data, cfg);
        swpac_write_gpr_xzr(st, d.rd, out);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_AUTIA:
    case SWPAC_OP_AUTIB:
    case SWPAC_OP_AUTDA:
    case SWPAC_OP_AUTDB:
    case SWPAC_OP_AUTIZA:
    case SWPAC_OP_AUTIZB:
    case SWPAC_OP_AUTDZA:
    case SWPAC_OP_AUTDZB: {
        uint64_t ptr = swpac_read_gpr_xzr(st, d.rd);
        uint64_t mod = d.zero_mod ? 0ULL : swpac_read_gpr_sp(st, d.rn);
        uint64_t out = swpac_auth_pac(ptr, mod, (enum swpac_key_id)d.key, d.is_data, cfg, &ok);
        swpac_write_gpr_xzr(st, d.rd, out);
        st->pc += 4ULL;
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_XPACI:
    case SWPAC_OP_XPACD: {
        uint64_t ptr = swpac_read_gpr_xzr(st, d.rd);
        swpac_write_gpr_xzr(st, d.rd, swpac_strip_ptr(ptr, d.is_data, vb));
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_PACGA: {
        uint64_t data = swpac_read_gpr_xzr(st, d.rn);
        uint64_t mod  = swpac_read_gpr_sp(st, d.rm);
        uint64_t klo  = cfg ? cfg->keys[SWPAC_KEY_GA].lo : 0ULL;
        uint64_t khi  = cfg ? cfg->keys[SWPAC_KEY_GA].hi : 0ULL;
        // pipa: in canonical mode an EL0 PACGA is the single instruction the patcher writes over it (LSL Xd, Xn, #32),
        // so a value signed by an emulated site verifies at a rewritten one. Low half zero, as on hardware. No integrity.
        uint64_t mac  = (cfg && cfg->mode == SWPAC_MODE_CANONICAL && !st->is_el1)
                            ? data << 32
                            : swpac_qarma64(data, mod, klo, khi) & 0xFFFFFFFF00000000ULL;
        swpac_write_gpr_xzr(st, d.rd, mac);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_BRAA:
    case SWPAC_OP_BRAB:
    case SWPAC_OP_BRAAZ:
    case SWPAC_OP_BRABZ: {
        uint64_t target = swpac_read_gpr_xzr(st, d.rn);
        uint64_t mod    = d.zero_mod ? 0ULL : swpac_read_gpr_sp(st, d.rm);
        st->pc = swpac_auth_pac(target, mod, (enum swpac_key_id)d.key, 0U, cfg, &ok);
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_BLRAA:
    case SWPAC_OP_BLRAB:
    case SWPAC_OP_BLRAAZ:
    case SWPAC_OP_BLRABZ: {
        uint64_t target = swpac_read_gpr_xzr(st, d.rn);
        uint64_t mod    = d.zero_mod ? 0ULL : swpac_read_gpr_sp(st, d.rm);
        uint64_t next_lr = st->pc + 4ULL;
        uint64_t dst = swpac_auth_pac(target, mod, (enum swpac_key_id)d.key, 0U, cfg, &ok);
        st->x[30] = next_lr;
        st->pc = dst;
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_RETAA:
    case SWPAC_OP_RETAB: {
        uint64_t target = st->x[30];
        uint64_t mod    = st->sp;
        st->pc = swpac_auth_pac(target, mod, (enum swpac_key_id)d.key, 0U, cfg, &ok);
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_ERETAA:
    case SWPAC_OP_ERETAB: {
        uint64_t target = st->elr_nested;
        uint64_t mod    = st->sp;
        st->elr_nested = swpac_auth_pac(target, mod, (enum swpac_key_id)d.key, 0U, cfg, &ok);
        st->pc = st->elr_nested;
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        res->is_eret = 1U;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_LDRAA:
    case SWPAC_OP_LDRAB: {
        uint64_t base = swpac_read_gpr_sp(st, d.rn);
        uint64_t auth_base = swpac_auth_pac(base, 0ULL, (enum swpac_key_id)d.key, 1U, cfg, &ok);
        uint64_t ea = auth_base + (uint64_t)(int64_t)d.simm;
        res->auth_ok = (uint8_t)(ok ? 1U : 0U);
        if (!ok || !mem || !mem->read64) {
            res->fault_addr = ea;
            res->status = SWPAC_RES_MEM_FAULT;
            return;
        }
        uint64_t loaded = 0ULL;
        if (mem->read64(mem->ctx, ea, &loaded) != 0) {
            res->fault_addr = ea;
            res->status = SWPAC_RES_MEM_FAULT;
            return;
        }
        if (d.writeback) swpac_write_gpr_sp(st, d.rn, ea);
        swpac_write_gpr_xzr(st, d.rd, loaded);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_FJCVTZS: {
        if (!mem || !mem->read_fp64) { res->status = SWPAC_RES_FP_FAULT; return; }
        uint64_t dn_bits = 0ULL;
        if (mem->read_fp64(mem->ctx, d.rn, &dn_bits) != 0) { res->status = SWPAC_RES_FP_FAULT; return; }
        uint32_t w = 0U, z = 0U;
        swpac_fjcvtzs(dn_bits, &w, &z);
        swpac_write_gpr_xzr(st, d.rd, (uint64_t)w);
        st->cpsr = (st->cpsr & ~SWPAC_PSR_NZCV_MASK) | (z ? SWPAC_PSR_Z_BIT : 0U);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_FRINTTS: {
        uint64_t q[2] = { 0ULL, 0ULL };
        if (!mem || !mem->read_fp64 || !mem->write_vec128 || mem->read_fp64(mem->ctx, d.rn, &q[0]) != 0) { res->status = SWPAC_RES_FP_FAULT; return; }
        q[0] = d.aux0 ? swpac_frintts(q[0], d.aux1, d.aux2)
                      : (uint64_t)swpac_f64_to_f32(swpac_frintts(swpac_f32_to_f64((uint32_t)q[0]), d.aux1, d.aux2));
        if (mem->write_vec128(mem->ctx, d.rd, q) != 0) { res->status = SWPAC_RES_FP_FAULT; return; }
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_LDAPRB:
    case SWPAC_OP_LDAPRH:
    case SWPAC_OP_LDAPR32:
    case SWPAC_OP_LDAPR64: {
        uint64_t addr = swpac_read_gpr_sp(st, d.rn);
        uint64_t loaded = 0ULL;
        int mrc = -1;
        if (mem && mem->read_mem) {
            mrc = mem->read_mem(mem->ctx, addr, d.aux0, &loaded);
        } else if (mem && mem->read64 && d.aux0 == 8U) {
            mrc = mem->read64(mem->ctx, addr, &loaded);
        }
        if (mrc != 0) {
            res->fault_addr = addr;
            res->status = SWPAC_RES_MEM_FAULT;
            return;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (d.aux0 == 1U) loaded &= 0xFFULL;
        else if (d.aux0 == 2U) loaded &= 0xFFFFULL;
        else if (d.aux0 == 4U) loaded &= 0xFFFFFFFFULL;
        swpac_write_gpr_xzr(st, d.rd, loaded);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_FCADD:
    case SWPAC_OP_FCMLA_VEC:
    case SWPAC_OP_FCMLA_IDX: {
        if (!mem || !mem->read_vec128 || !mem->write_vec128) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        uint64_t vd[2] = {0ULL, 0ULL}, vn[2] = {0ULL, 0ULL}, vm[2] = {0ULL, 0ULL};
        if (mem->read_vec128(mem->ctx, d.rn, vn) != 0 ||
            mem->read_vec128(mem->ctx, d.rm, vm) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        if (d.op != SWPAC_OP_FCADD && mem->read_vec128(mem->ctx, d.rd, vd) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        if (d.op == SWPAC_OP_FCADD) {
            swpac_exec_fcadd(vd, vn, vm, d.aux0, d.aux1, d.aux2);
        } else {
            swpac_exec_fcmla(vd, vn, vm, d.aux0, d.aux1, d.aux2,
                             d.op == SWPAC_OP_FCMLA_IDX, d.aux3);
        }
        if (mem->write_vec128(mem->ctx, d.rd, vd) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_CFINV:
        st->cpsr ^= SWPAC_PSR_C_BIT;
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_RMIF: {
        uint64_t val = swpac_read_gpr_xzr(st, d.rn);
        unsigned sh = d.aux0 & 63U;
        uint64_t rot = (sh == 0U) ? val : ((val >> sh) | (val << (64U - sh)));
        uint32_t m32 = ((uint32_t)(d.aux1 & 0xFU)) << 28;
        uint32_t bits = ((uint32_t)(rot & 0xFU)) << 28;
        st->cpsr = (st->cpsr & ~m32) | (bits & m32);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_SETF8:
    case SWPAC_OP_SETF16: {
        uint32_t val = (uint32_t)swpac_read_gpr_xzr(st, d.rn);
        unsigned msb = (d.op == SWPAC_OP_SETF16) ? 15U : 7U;
        uint32_t wmask = (d.op == SWPAC_OP_SETF16) ? 0xFFFFU : 0xFFU;
        uint32_t n = (val >> msb) & 1U;
        uint32_t z = ((val & wmask) == 0U) ? 1U : 0U;
        uint32_t v = ((val >> (msb + 1U)) ^ (val >> msb)) & 1U;
        // C flag is strictly preserved by SETF8/SETF16!
        uint32_t clear_nzv = SWPAC_PSR_N_BIT | SWPAC_PSR_Z_BIT | SWPAC_PSR_V_BIT;
        st->cpsr = (st->cpsr & ~clear_nzv)
                 | (n ? SWPAC_PSR_N_BIT : 0U)
                 | (z ? SWPAC_PSR_Z_BIT : 0U)
                 | (v ? SWPAC_PSR_V_BIT : 0U);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_MRS_DIT:
        swpac_write_gpr_xzr(st, d.rd, (uint64_t)(st->cpsr & SWPAC_PSR_DIT_BIT));
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_MSR_DIT_REG: {
        uint64_t v = swpac_read_gpr_xzr(st, d.rd);
        st->cpsr = (st->cpsr & ~SWPAC_PSR_DIT_BIT) | ((uint32_t)v & SWPAC_PSR_DIT_BIT);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_MSR_DIT_IMM:
        st->cpsr = (st->cpsr & ~SWPAC_PSR_DIT_BIT) | ((d.aux0 & 1U) ? SWPAC_PSR_DIT_BIT : 0U);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_MRS_SSBS:
        swpac_write_gpr_xzr(st, d.rd, (uint64_t)(st->cpsr & SWPAC_PSR_SSBS_BIT));
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_MSR_SSBS_REG: {
        uint64_t v = swpac_read_gpr_xzr(st, d.rd);
        st->cpsr = (st->cpsr & ~SWPAC_PSR_SSBS_BIT) | ((uint32_t)v & SWPAC_PSR_SSBS_BIT);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    case SWPAC_OP_MSR_SSBS_IMM:
        st->cpsr = (st->cpsr & ~SWPAC_PSR_SSBS_BIT) | ((d.aux0 & 1U) ? SWPAC_PSR_SSBS_BIT : 0U);
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_SB:
        // ARMv8.5 FEAT_SB (Speculation Barrier, 0xD50330FF): architecturally a speculation barrier
        // with no architectural register/flag side effects; exception entry/return already serializes.
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;

    case SWPAC_OP_EOR3:
    case SWPAC_OP_BCAX:
    case SWPAC_OP_RAX1:
    case SWPAC_OP_XAR:
    case SWPAC_OP_SHA512H:
    case SWPAC_OP_SHA512H2:
    case SWPAC_OP_SHA512SU0:
    case SWPAC_OP_SHA512SU1: {
        if (!mem || !mem->read_vec128 || !mem->write_vec128) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        uint64_t vd[2] = {0ULL, 0ULL}, vn[2] = {0ULL, 0ULL}, vm[2] = {0ULL, 0ULL}, va[2] = {0ULL, 0ULL};
        uint64_t out[2] = {0ULL, 0ULL};
        if (mem->read_vec128(mem->ctx, d.rn, vn) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        if (d.op != SWPAC_OP_SHA512SU0 && mem->read_vec128(mem->ctx, d.rm, vm) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        if ((d.op == SWPAC_OP_EOR3 || d.op == SWPAC_OP_BCAX) &&
            mem->read_vec128(mem->ctx, d.aux0, va) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        if (d.op >= SWPAC_OP_SHA512H && mem->read_vec128(mem->ctx, d.rd, vd) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        switch (d.op) {
        case SWPAC_OP_EOR3:
            out[0] = vn[0] ^ vm[0] ^ va[0];
            out[1] = vn[1] ^ vm[1] ^ va[1];
            break;
        case SWPAC_OP_BCAX:
            out[0] = vn[0] ^ (vm[0] & ~va[0]);
            out[1] = vn[1] ^ (vm[1] & ~va[1]);
            break;
        case SWPAC_OP_RAX1:
            out[0] = vn[0] ^ swpac_rol64(vm[0], 1U);
            out[1] = vn[1] ^ swpac_rol64(vm[1], 1U);
            break;
        case SWPAC_OP_XAR:
            out[0] = swpac_ror64(vn[0] ^ vm[0], d.aux0);
            out[1] = swpac_ror64(vn[1] ^ vm[1], d.aux0);
            break;
        case SWPAC_OP_SHA512H: {
            uint64_t v1 = vd[1] + swpac_sha512_S1(vm[1]) + swpac_sha512_ch(vm[1], vn[0], vn[1]);
            uint64_t e1 = v1 + vm[0];
            out[0] = vd[0] + swpac_sha512_S1(e1) + swpac_sha512_ch(e1, vm[1], vn[0]);
            out[1] = v1;
            break;
        }
        case SWPAC_OP_SHA512H2: {
            uint64_t v1 = vd[1] + swpac_sha512_S0(vm[0]) + swpac_sha512_maj(vm[0], vm[1], vn[0]);
            out[0] = vd[0] + swpac_sha512_S0(v1) + swpac_sha512_maj(v1, vm[0], vm[1]);
            out[1] = v1;
            break;
        }
        case SWPAC_OP_SHA512SU0:
            out[0] = vd[0] + swpac_sha512_s0(vd[1]);
            out[1] = vd[1] + swpac_sha512_s0(vn[0]);
            break;
        case SWPAC_OP_SHA512SU1:
            out[0] = vd[0] + swpac_sha512_s1(vn[0]) + vm[0];
            out[1] = vd[1] + swpac_sha512_s1(vn[1]) + vm[1];
            break;
        default:
            return;
        }
        if (mem->write_vec128(mem->ctx, d.rd, out) != 0) {
            res->status = SWPAC_RES_FP_FAULT;
            return;
        }
        st->pc += 4ULL;
        res->status = SWPAC_RES_OK;
        return;
    }

    default:
        return;
    }
}

static inline void swpac_emulate(struct swpac_cpu_state *st, uint32_t insn,
                                 const struct swpac_config *cfg,
                                 const struct swpac_mem_ops *mem,
                                 struct swpac_exec_result *res) {
    if (!swpac_may_be_emulated(insn)) {
        res->status          = SWPAC_RES_UNHANDLED;
        res->op              = SWPAC_OP_NONE;
        res->fault_addr      = 0ULL;
        res->auth_ok         = 1U;
        res->can_tier2_patch = 0U;
        res->is_eret         = 0U;
        return;
    }
    struct swpac_decoded d = swpac_decode(insn);
    swpac_emulate_decoded(st, &d, cfg, mem, res);
}

#ifdef __cplusplus
}
#endif

#endif
