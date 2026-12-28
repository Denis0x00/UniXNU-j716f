#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tier 1 Offline Static ARM64e Mach-O / Prelink / Fileset / Shared-Cache PAC Rewriter.

Rewrites 1-to-1 non-HINT ARMv8.3-A Pointer Authentication instructions inside executable
sections (`__TEXT,__text`, `__TEXT_EXEC,__text`, `__PLK_TEXT_EXEC`, `__PRELINK_TEXT`,
`__KLD`, stubs) to ARMv8.2-A equivalents so SM8250 (Kryo 585 / Cortex-A77+A55, ARMv8.2-A
without FEAT_PAuth) runs arm64e code at near-native speed with minimal Tier 2/3 traps.

Strictly respects:
  1. `LC_DATA_IN_CODE` (0x29) entries in every Mach-O slice and `LC_FILESET_ENTRY` image.
  2. UniXNU `kits/XnuPrelink/emit_prelink.py` known inline literal pools (`SHA256_K_DIGEST`,
     `VECTOR_REPEAT_DIGEST`, `ADLER32_VECTOR_DIGEST`, and all 6 `MATH_LITERAL_POOLS`)
     verified by full SHA-256 digest at 4-byte aligned offsets.
  3. PC-relative `LDR (literal)` (`Wt`/`Xt`/`LDRSW`/`St`/`Dt`/`Qt`) target spans inside
     executable sections (excluding `PRFM`).

1-to-1 Rewrite Table (canonical / unsigned-pointer mode):
  - `PACIA/B`, `PACDA/B`, `PACIZA/B`, `PACDZA/B`  -> `NOP` (0xD503201F)
  - `AUTIA/B`, `AUTDA/B`, `AUTIZA/B`, `AUTDZA/B`  -> `NOP` (0xD503201F)
  - `XPACI`, `XPACD`                              -> `NOP` (0xD503201F)
  - `RETAA`, `RETAB`                              -> `RET` (0xD65F03C0)
  - `ERETAA`, `ERETAB`                            -> `ERET` (0xD69F03E0)
  - `BRAA`, `BRAB`, `BRAAZ`, `BRABZ`              -> `BR Xn` (0xD61F0000 | Rn<<5)
  - `BLRAA`, `BLRAB`, `BLRAAZ`, `BLRABZ`          -> `BLR Xn` (0xD63F0000 | Rn<<5)
  - `PACGA Xd, Xn, Xm`                            -> `EOR Xd, Xn, Xm` (Rm!=31) / `MOV Xd, Xn` (Rm==31) / `NOP` (Rd==31)
  - `LDRAA`, `LDRAB` (in-range):
      * W=0, offset in [0, +4088]                 -> `LDR Xt, [Xn, #off]` (unsigned imm12)
      * W=0, offset in [-256, -8]                 -> `LDUR Xt, [Xn, #off]` (signed imm9)
      * W=1, offset in [-256, +248]               -> `LDR Xt, [Xn, #off]!` (pre-index simm9)
  - ARMv8.3 `FEAT_LRCPC`:
      * `LDAPRB Wt, [Xn|SP]` (0x38BFC000)         -> `LDARB Wt, [Xn|SP]` (0x08DFFC00)
      * `LDAPRH Wt, [Xn|SP]` (0x78BFC000)         -> `LDARH Wt, [Xn|SP]` (0x48DFFC00)
      * `LDAPR  Wt, [Xn|SP]` (0xB8BFC000)         -> `LDAR  Wt, [Xn|SP]` (0x88DFFC00)
      * `LDAPR  Xt, [Xn|SP]` (0xF8BFC000)         -> `LDAR  Xt, [Xn|SP]` (0xC8DFFC00)
  - ARMv8.4/v8.5 `DIT` / `SSBS` (immediate & register forms):
      * `MSR DIT,  #imm4`    (0xD5034x5F)         -> `NOP` (0xD503201F)
      * `MSR SSBS, #imm4`    (0xD5034x3F)         -> `NOP` (0xD503201F)
      * `MRS Xt, DIT/SSBS`   (0xD53B42A0/C0)      -> `MOV Xt, XZR` (0xAA1F03E0 | Rt; `NOP` if Rt==31)
      * `MSR DIT/SSBS, Xt`   (0xD51B42A0/C0)      -> `NOP` (0xD503201F)

Strictly NOT rewritten (left intact and counted for Tier 3 trap emulator):
  - Out-of-range `LDRAA`/`LDRAB` (W=0 offset < -256; W=1 offset < -256 or > +248)
  - `FJCVTZS` (ARMv8.3-A JS float-to-int32 conversion)
  - ARMv8.3 `FEAT_FCMA`: `FCADD`, `FCMLA` (vector & indexed)
  - ARMv8.4 `FEAT_FlagM`: `CFINV`, `RMIF`, `SETF8`, `SETF16`
  - HINT-space PAC instructions (`PACIASP/IBSP/AUTIASP/IBSP/.../XPACLRI`) are already
    native hardware NOPs on ARMv8.2-A and are left untouched (counted as `hint_nop_native`).
"""
from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile

# ============================================================================
# 1. Mach-O & Fat / Fileset / Shared-Cache Constants
# ============================================================================

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
DYLD_CACHE_PREFIX = b"dyld_v1"

CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_MASK = 0x00FFFFFF
CPU_SUBTYPE_ARM64_ALL = 0
CPU_SUBTYPE_ARM64_V8 = 1
CPU_SUBTYPE_ARM64E = 2

LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D
LC_DATA_IN_CODE = 0x29
LC_FILESET_ENTRY = 0x80000035

VM_PROT_EXECUTE = 0x4
SECTION_TYPE_MASK = 0x000000FF
S_ZEROFILL = 0x1
S_GB_ZEROFILL = 0xC
S_THREAD_LOCAL_ZEROFILL = 0x12
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

EXEC_SEGMENTS = frozenset({
    "__TEXT",
    "__TEXT_EXEC",
    "__PLK_TEXT_EXEC",
    "__PRELINK_TEXT",
    "__KLD",
})

EXEC_SECTIONS = frozenset({
    ("__TEXT", "__text"),
    ("__TEXT", "__stubs"),
    ("__TEXT", "__auth_stubs"),
    ("__TEXT", "__stub_helper"),
    ("__TEXT_EXEC", "__text"),
    ("__TEXT_EXEC", "__stubs"),
    ("__TEXT_EXEC", "__auth_stubs"),
    ("__PLK_TEXT_EXEC", "__text"),
    ("__PRELINK_TEXT", "__text"),
    ("__KLD", "__text"),
})

# ============================================================================
# 2. UniXNU emit_prelink.py Known Inline Literal Pools (verified by SHA-256)
# ============================================================================

SHA256_K_DIGEST = "74ef7306e7452d6859b6463ce496b8df30925f69e1b2969e1f3f34bbc9c6af04"
VECTOR_REPEAT_DIGEST = "f7bb30778915b574b63a17573babfdeb97251ae92fb57e7302e69783f454f92a"
ADLER32_VECTOR_DIGEST = "48bdf8e57f8647f2ef3cfda5b500209c4be9b5742632db0ff3614aca8d7ee63d"

MATH_LITERAL_POOLS = (
    ("00000000004a87c0f039fafe422e8640", 2160, "1a5eb119b57d453a6123eb839b259b96f2ff4f687fc8aabfdcf965ded106df81"),
    ("0000807f0000f042db0f493f00008039", 1248, "92c7b2f87685a1e7a92cad6e7d408fdbc03bd67d1207b6579214040f413b2161"),
    ("1f2003d500000000001018c00ee52615", 2188, "c103ce1f2e204bbbfcc2069de79758b0ea399e5e7b39b2b8337cbf3d3f7f960a"),
    ("0000c1c00000807fff799f501344d33f", 1088, "22b9e038ad1cbdef1265a71f9213354287637a561eaa52f9ec25f90d10bd0a7c"),
    ("0000c1c00000807f0000000084aec68f", 212, "43ef8598a507444b21d8a2abbe4065554baaa3b6a29dbe390465cc0ba0dfbe28"),
    ("9b1a86a049faa8bd053f4e7b9dee213e", 56, "e874aeba59eebdebdf68d18b1196d1ca6aeee12b110985a856f8fe404e0c76ee"),
)

KNOWN_LITERAL_SPECS = (
    (bytes.fromhex("982f8a42"), 256, SHA256_K_DIGEST, 0, "sha256_k"),
    (bytes.fromhex("0001000100010001"), 528, VECTOR_REPEAT_DIGEST, 64, "vector_repeat"),
    (bytes(range(32, 24, -1)), 40, ADLER32_VECTOR_DIGEST, 0, "adler32_vector"),
    *(
        (bytes.fromhex(prefix), size, digest, 0, f"math_pool_{idx}")
        for idx, (prefix, size, digest) in enumerate(MATH_LITERAL_POOLS)
    ),
)

# ============================================================================
# 3. ARMv8.3-A PAC / ARMv8.3+ Instruction Decoder & 1-to-1 Rewriter
# ============================================================================

ARM64_NOP = 0xD503201F
ARM64_RET = 0xD65F03C0
ARM64_ERET = 0xD69F03E0
ARM64_BR_BASE = 0xD61F0000
ARM64_BLR_BASE = 0xD63F0000
ARM64_EOR_BASE = 0xCA000000
ARM64_MOV_BASE = 0xAA0003E0
ARM64_MOV_XZR_BASE = 0xAA1F03E0
ARM64_LDR_UOFF_BASE = 0xF9400000
ARM64_LDUR_BASE = 0xF8400000
ARM64_LDR_PRE_BASE = 0xF8400C00

# HINT-space PAC instructions execute natively as hardware NOPs on ARMv8.2-A.
HINT_PAC_OPCODES = {
    0xD50320FF: "xpaclri",
    0xD503211F: "pacia1716",
    0xD503215F: "pacib1716",
    0xD503219F: "autia1716",
    0xD50321DF: "autib1716",
    0xD503231F: "paciaz",
    0xD503233F: "paciasp",
    0xD503235F: "pacibz",
    0xD503237F: "pacibsp",
    0xD503239F: "autiaz",
    0xD50323BF: "autiasp",
    0xD50323DF: "autibz",
    0xD50323FF: "autibsp",
}

DP1_TWO_REG_OPS = {
    0xDAC10000: "pacia",
    0xDAC10400: "pacib",
    0xDAC10800: "pacda",
    0xDAC10C00: "pacdb",
    0xDAC11000: "autia",
    0xDAC11400: "autib",
    0xDAC11800: "autda",
    0xDAC11C00: "autdb",
}

DP1_ONE_REG_OPS = {
    0xDAC123E0: "paciza",
    0xDAC127E0: "pacizb",
    0xDAC12BE0: "pacdza",
    0xDAC12FE0: "pacdzb",
    0xDAC133E0: "autiza",
    0xDAC137E0: "autizb",
    0xDAC13BE0: "autdza",
    0xDAC13FE0: "autdzb",
    0xDAC143E0: "xpaci",
    0xDAC147E0: "xpacd",
}

BRANCH_ZERO_MOD_OPS = {
    0xD61F081F: ("braaz", ARM64_BR_BASE),
    0xD61F0C1F: ("brabz", ARM64_BR_BASE),
    0xD63F081F: ("blraaz", ARM64_BLR_BASE),
    0xD63F0C1F: ("blrabz", ARM64_BLR_BASE),
}

BRANCH_REG_MOD_OPS = {
    0xD71F0800: ("braa", ARM64_BR_BASE),
    0xD71F0C00: ("brab", ARM64_BR_BASE),
    0xD73F0800: ("blraa", ARM64_BLR_BASE),
    0xD73F0C00: ("blrab", ARM64_BLR_BASE),
}

# ARMv8.3 FEAT_LRCPC: LDAPR* -> LDAR* (stronger acquire ordering; 100% safe on ARMv8.2-A)
LRCPC_TO_LDAR_OPS = {
    0x38BFC000: ("ldaprb", 0x08DFFC00),
    0x78BFC000: ("ldaprh", 0x48DFFC00),
    0xB8BFC000: ("ldapr32", 0x88DFFC00),
    0xF8BFC000: ("ldapr64", 0xC8DFFC00),
}

# ARMv8.4/v8.5 PSTATE immediate forms: MSR SSBS/DIT, #imm4 -> NOP
PSTATE_IMM_OPS = {
    0xD503403F: "msr_ssbs_imm",
    0xD503405F: "msr_dit_imm",
}

# ARMv8.4/v8.5 system-register forms for DIT/SSBS (rewritten in canonical mode to eliminate cswitch.s traps)
SYSREG_DIT_SSBS_OPS = {
    0xD53B42A0: ("mrs_dit", True),
    0xD51B42A0: ("msr_dit_reg", False),
    0xD53B42C0: ("mrs_ssbs", True),
    0xD51B42C0: ("msr_ssbs_reg", False),
}

LDAPR_MNEMONICS = frozenset({"ldaprb", "ldaprh", "ldapr32", "ldapr64"})
PSTATE_MNEMONICS = frozenset({"msr_dit_imm", "msr_ssbs_imm", "mrs_dit", "msr_dit_reg", "mrs_ssbs", "msr_ssbs_reg"})

# Status tokens returned by decode_and_rewrite_word:
#   "unchanged"       - normal non-PAC instruction
#   "hint_nop_native" - ARMv8.3 HINT-space PAC instruction (already native NOP on ARMv8.2-A)
#   "rewritten"       - 1-to-1 rewritten to ARMv8.2-A instruction
#   "fallback"        - ARMv8.3+ instruction that cannot be 1-to-1 rewritten (Tier 3 trap)


def decode_and_rewrite_word(word: int) -> tuple[int, str, str]:
    """Classify and optionally rewrite one 32-bit little-endian ARM64 instruction word.

    Returns (new_word, status, mnemonic).
    """
    # 1. HINT-space PAC instructions (native NOP on ARMv8.2-A)
    hint_name = HINT_PAC_OPCODES.get(word)
    if hint_name is not None:
        return word, "hint_nop_native", hint_name

    # 2. RETAA / RETAB -> RET (0xD65F03C0)
    if word == 0xD65F0BFF:
        return ARM64_RET, "rewritten", "retaa"
    if word == 0xD65F0FFF:
        return ARM64_RET, "rewritten", "retab"

    # 3. ERETAA / ERETAB -> ERET (0xD69F03E0) — eliminates SP1 exception_return traps
    if word == 0xD69F0BFF:
        return ARM64_ERET, "rewritten", "eretaa"
    if word == 0xD69F0FFF:
        return ARM64_ERET, "rewritten", "eretab"

    # 4. Data-processing 1-source PAC* / AUT* / XPAC* -> NOP
    top_10 = word & 0xFFFFFC00
    dp1_two = DP1_TWO_REG_OPS.get(top_10)
    if dp1_two is not None:
        return ARM64_NOP, "rewritten", dp1_two

    top_5 = word & 0xFFFFFFE0
    dp1_one = DP1_ONE_REG_OPS.get(top_5)
    if dp1_one is not None:
        return ARM64_NOP, "rewritten", dp1_one

    # 5. PACGA Xd, Xn, Xm -> EOR Xd, Xn, Xm (Rm != 31) / MOV Xd, Xn (Rm == 31) / NOP (Rd == 31)
    #    Eliminates SP1 fleh_dispatch64 -> _ml_sign_thread_state traps with a deterministic 1-insn hash.
    if (word & 0xFFE0FC00) == 0x9AC03000:
        rm = (word >> 16) & 0x1F
        rn = (word >> 5) & 0x1F
        rd = word & 0x1F
        if rd == 31:
            return ARM64_NOP, "rewritten", "pacga"
        if rm == 31:
            return ARM64_MOV_BASE | (rn << 16) | rd, "rewritten", "pacga"
        return ARM64_EOR_BASE | (rm << 16) | (rn << 5) | rd, "rewritten", "pacga"

    # 6. FJCVTZS (ARMv8.3-A JS float-to-int32) -> strictly fallback
    if top_10 == 0x1E7E0000:
        return word, "fallback", "fjcvtzs"

    # 7. BRAAZ / BRABZ / BLRAAZ / BLRABZ -> BR Xn / BLR Xn
    br_z = BRANCH_ZERO_MOD_OPS.get(word & 0xFFFFFC1F)
    if br_z is not None:
        name, base = br_z
        rn = (word >> 5) & 0x1F
        return base | (rn << 5), "rewritten", name

    # 8. BRAA / BRAB / BLRAA / BLRAB -> BR Xn / BLR Xn
    br_r = BRANCH_REG_MOD_OPS.get(top_10)
    if br_r is not None:
        name, base = br_r
        rn = (word >> 5) & 0x1F
        return base | (rn << 5), "rewritten", name

    # 9. LDRAA / LDRAB (bits [31:24]=0xF8, [23]=M, [22]=S, [21]=1, [20:12]=imm9, [11]=W, [10]=1)
    if (word & 0xFF200400) == 0xF8200400:
        m_key = (word >> 23) & 1
        s_bit = (word >> 22) & 1
        imm9 = (word >> 12) & 0x1FF
        w_bit = (word >> 11) & 1
        rn = (word >> 5) & 0x1F
        rt = word & 0x1F
        base_name = "ldrab" if m_key else "ldraa"

        simm10 = (s_bit << 9) | imm9
        if s_bit:
            simm10 -= 1024
        byte_off = simm10 * 8

        if w_bit == 0:
            if 0 <= byte_off <= 4088:
                imm12 = byte_off >> 3
                return ARM64_LDR_UOFF_BASE | (imm12 << 10) | (rn << 5) | rt, "rewritten", base_name
            if -256 <= byte_off < 0:
                return ARM64_LDUR_BASE | ((byte_off & 0x1FF) << 12) | (rn << 5) | rt, "rewritten", base_name
            return word, "fallback", f"{base_name}_oob"

        # Pre-index writeback (W == 1): 9-bit signed unscaled immediate [-256, +248]
        # Also refuse constrained-unpredictable writeback (Rn == Rt && Rn != 31).
        if -256 <= byte_off <= 248 and not (rn == rt and rn != 31):
            return ARM64_LDR_PRE_BASE | ((byte_off & 0x1FF) << 12) | (rn << 5) | rt, "rewritten", f"{base_name}_pre"
        return word, "fallback", f"{base_name}_pre_oob"

    # 10. ARMv8.3 FEAT_LRCPC: LDAPRB/LDAPRH/LDAPR32/LDAPR64 -> LDARB/LDARH/LDAR32/LDAR64
    lrcpc = LRCPC_TO_LDAR_OPS.get(top_10)
    if lrcpc is not None:
        name, ldar_base = lrcpc
        return ldar_base | (word & 0x3FF), "rewritten", name

    # 11. ARMv8.4/v8.5 PSTATE immediate: MSR SSBS/DIT, #imm4 -> NOP
    pstate_name = PSTATE_IMM_OPS.get(word & 0xFFFFF0FF)
    if pstate_name is not None:
        return ARM64_NOP, "rewritten", pstate_name

    # 12. ARMv8.4/v8.5 MRS/MSR register forms for DIT/SSBS -> MOV Xt, XZR / NOP (eliminates cswitch.s traps)
    sysreg = SYSREG_DIT_SSBS_OPS.get(top_5)
    if sysreg is not None:
        sysreg_name, is_mrs = sysreg
        rt = word & 0x1F
        if is_mrs:
            return (ARM64_NOP if rt == 31 else (ARM64_MOV_XZR_BASE | rt)), "rewritten", sysreg_name
        return ARM64_NOP, "rewritten", sysreg_name

    # 13. ARMv8.4 FEAT_FlagM: CFINV, RMIF, SETF8, SETF16 -> Tier-3 fallback
    if word == 0xD500401F:
        return word, "fallback", "cfinv"
    if (word & 0xFFE07C10) == 0xBA000400:
        return word, "fallback", "rmif"
    top_10_rm = word & 0xFFFFFC1F
    if top_10_rm == 0x3A00080D:
        return word, "fallback", "setf8"
    if top_10_rm == 0x3A00480D:
        return word, "fallback", "setf16"

    # 14. ARMv8.3 FEAT_FCMA: FCADD, FCMLA (vector & indexed) -> Tier-3 fallback
    if (word & 0xBF20EC00) == 0x2E00E400:
        q_bit = (word >> 30) & 1
        sz = (word >> 22) & 3
        if sz in (1, 2) or (sz == 3 and q_bit == 1):
            return word, "fallback", "fcadd"
    if (word & 0xBF20E400) == 0x2E00C400:
        q_bit = (word >> 30) & 1
        sz = (word >> 22) & 3
        if sz in (1, 2) or (sz == 3 and q_bit == 1):
            return word, "fallback", "fcmla"
    if (word & 0xBF009400) == 0x2F001000:
        q_bit = (word >> 30) & 1
        sz = (word >> 22) & 3
        l_bit = (word >> 21) & 1
        if sz == 1 or (sz == 2 and q_bit == 1 and l_bit == 0):
            return word, "fallback", "fcmla_elem"

    return word, "unchanged", ""


# ============================================================================
# 4. Interval Merging, Literal Pool & LDR (literal) Data Protection
# ============================================================================

def merge_intervals(intervals: list[tuple[int, int]]) -> list[tuple[int, int]]:
    if not intervals:
        return []
    ordered = sorted((s, e) for s, e in intervals if e > s)
    if not ordered:
        return []
    merged = [ordered[0]]
    for s, e in ordered[1:]:
        ps, pe = merged[-1]
        if s <= pe:
            merged[-1] = (ps, max(pe, e))
        else:
            merged.append((s, e))
    return merged


def offset_in_intervals(offset: int, intervals: list[tuple[int, int]]) -> bool:
    lo, hi = 0, len(intervals) - 1
    while lo <= hi:
        mid = (lo + hi) >> 1
        s, e = intervals[mid]
        if offset < s:
            hi = mid - 1
        elif offset >= e:
            lo = mid + 1
        else:
            return True
    return False


def find_known_literal_pools(blob: bytes | memoryview) -> list[tuple[int, int, str]]:
    """Locate UniXNU emit_prelink.py known inline data pools by full SHA-256 digest."""
    raw = bytes(blob) if not isinstance(blob, (bytes, bytearray)) else blob
    found: list[tuple[int, int, str]] = []
    n = len(raw)
    for prefix, size, digest, prefix_offset, label in KNOWN_LITERAL_SPECS:
        search = 0
        while True:
            hit = raw.find(prefix, search)
            if hit < 0:
                break
            start = hit - prefix_offset
            if start >= 0 and (start & 3) == 0 and start + size <= n:
                if hashlib.sha256(raw[start : start + size]).hexdigest() == digest:
                    found.append((start, start + size, label))
            search = hit + 4
    return found


def find_ldr_literal_targets(
    blob: bytes | memoryview,
    excluded_intervals: list[tuple[int, int]],
) -> list[tuple[int, int]]:
    """Find inline literal-pool spans referenced by ARM64 PC-relative LDR (literal) instructions."""
    n = len(blob)
    targets: list[tuple[int, int]] = []
    for off in range(0, n - 3, 4):
        if offset_in_intervals(off, excluded_intervals):
            continue
        (word,) = struct.unpack_from("<I", blob, off)
        # LDR (literal): bits [29:27] = 011, [25:24] = 00 -> (word & 0x3B000000) == 0x18000000
        if (word & 0x3B000000) != 0x18000000:
            continue
        opc = (word >> 30) & 3
        v_bit = (word >> 26) & 1
        if v_bit == 0:
            if opc == 3:  # PRFM (literal) may prefetch instructions; do not mark target as data
                continue
            width = 8 if opc == 1 else 4  # opc 0=Wt(4), 1=Xt(8), 2=LDRSW(4)
        else:
            if opc == 3:  # unallocated
                continue
            width = 4 << opc  # opc 0=St(4), 1=Dt(8), 2=Qt(16)

        imm19 = (word >> 5) & 0x7FFFF
        if imm19 & 0x40000:
            imm19 -= 0x80000
        target = off + (imm19 << 2)
        if 0 <= target and target + width <= n:
            targets.append((target, target + width))
    return merge_intervals(targets)


# ============================================================================
# 5. Mach-O 64 / Fat / Fileset / Shared-Cache Parser
# ============================================================================

def _cstr(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("ascii", "replace")


def _parse_macho64_image(
    data: bytes | bytearray,
    img_offset: int,
    img_size: int,
    *,
    allow_arm64: bool,
    image_label: str,
    seen_images: set[int],
    data_base_offset: int | None = None,
) -> dict:
    """Parse one 64-bit Mach-O image (and any LC_FILESET_ENTRY child Mach-Os)."""
    if img_offset in seen_images:
        return {"skipped_duplicate": True}
    seen_images.add(img_offset)

    base_off = img_offset if data_base_offset is None else data_base_offset
    base_end = (img_offset + img_size) if data_base_offset is None else len(data)

    if img_offset < 0 or img_offset + 32 > len(data) or img_size < 32:
        raise ValueError(f"{image_label}: truncated Mach-O 64 header at {img_offset:#x}")

    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _reserved = struct.unpack_from(
        "<8I", data, img_offset
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"{image_label}: unsupported Mach-O magic {magic:#x} at {img_offset:#x}")

    subtype_lo = cpusubtype & CPU_SUBTYPE_MASK
    is_arm64 = cputype == CPU_TYPE_ARM64
    is_arm64e = is_arm64 and subtype_lo == CPU_SUBTYPE_ARM64E
    eligible = is_arm64e or (allow_arm64 and is_arm64 and subtype_lo in (CPU_SUBTYPE_ARM64_ALL, CPU_SUBTYPE_ARM64_V8))

    if img_offset + 32 + sizeofcmds > len(data):
        raise ValueError(f"{image_label}: load commands exceed file size")

    sections: list[dict] = []
    data_in_code: list[tuple[int, int]] = []
    fileset_entries: list[tuple[int, str]] = []
    has_code_signature = False

    cursor = img_offset + 32
    end_cmds = cursor + sizeofcmds
    for _ in range(ncmds):
        if cursor + 8 > end_cmds:
            raise ValueError(f"{image_label}: truncated load command at {cursor:#x}")
        cmd, cmdsize = struct.unpack_from("<II", data, cursor)
        if cmdsize < 8 or cursor + cmdsize > end_cmds:
            raise ValueError(f"{image_label}: invalid load command size {cmdsize} at {cursor:#x}")

        if cmd == LC_SEGMENT_64 and cmdsize >= 72:
            segname = _cstr(data[cursor + 8 : cursor + 24])
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, _segflags = struct.unpack_from(
                "<QQQQIIII", data, cursor + 24
            )
            # Strictly require VM_PROT_EXECUTE on linked images (filetype != MH_OBJECT=1).
            # In MH_FILESET kernelcaches, outer __PRELINK_TEXT,__text has maxprot=initprot=1 (RO!)
            # even when legacy section flags carry S_ATTR_PURE_INSTRUCTIONS — it holds kext Mach-O
            # headers, strings, and read-only FIPS KAT vectors and MUST NEVER be rewritten!
            seg_exec = bool((initprot & VM_PROT_EXECUTE) or (maxprot & VM_PROT_EXECUTE))
            if filetype == 1 and maxprot == 0 and initprot == 0:
                seg_exec = segname in EXEC_SEGMENTS
            if seg_exec and nsects == 0 and segname in ("__TEXT_EXEC", "__PLK_TEXT_EXEC") and filesize >= 4:
                abs_off = base_off + fileoff
                if abs_off + filesize <= base_end:
                    sections.append({
                        "image": image_label,
                        "segname": segname,
                        "sectname": "(segment)",
                        "fileoff": abs_off,
                        "size": filesize,
                        "vmaddr": vmaddr,
                    })
            sec_cursor = cursor + 72
            for _s in range(nsects):
                if sec_cursor + 80 > cursor + cmdsize:
                    raise ValueError(f"{image_label}: truncated section_64 in {segname}")
                sectname = _cstr(data[sec_cursor : sec_cursor + 16])
                s_segname = _cstr(data[sec_cursor + 16 : sec_cursor + 32])
                s_addr, s_size, s_offset, _align, _reloff, _nreloc, s_flags = struct.unpack_from(
                    "<QQIIIII", data, sec_cursor + 32
                )
                sec_cursor += 80
                stype = s_flags & SECTION_TYPE_MASK
                if stype in (S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL) or s_size < 4 or s_offset == 0:
                    continue
                is_instr = bool(s_flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
                is_named_exec = (s_segname, sectname) in EXEC_SECTIONS
                if seg_exec and (is_named_exec or is_instr):
                    abs_off = base_off + s_offset
                    if abs_off + s_size <= base_end:
                        sections.append({
                            "image": image_label,
                            "segname": s_segname,
                            "sectname": sectname,
                            "fileoff": abs_off,
                            "size": s_size,
                            "vmaddr": s_addr,
                        })

        elif cmd == LC_DATA_IN_CODE and cmdsize >= 16:
            dataoff, datasize = struct.unpack_from("<II", data, cursor + 8)
            if datasize > 0 and base_off + dataoff + datasize <= base_end:
                for pos in range(base_off + dataoff, base_off + dataoff + datasize - 7, 8):
                    d_off, d_len, _d_kind = struct.unpack_from("<IHH", data, pos)
                    if d_len > 0:
                        data_in_code.append((img_offset + d_off, img_offset + d_off + d_len))

        elif cmd == LC_CODE_SIGNATURE:
            has_code_signature = True

        elif cmd == LC_FILESET_ENTRY and cmdsize >= 32:
            _fs_vmaddr, fs_fileoff, entry_id_off, _res = struct.unpack_from("<QQII", data, cursor + 8)
            entry_name = f"fileset@{fs_fileoff:#x}"
            if 32 <= entry_id_off < cmdsize:
                entry_name = _cstr(data[cursor + entry_id_off : cursor + cmdsize])
            if fs_fileoff > 0 and base_off + fs_fileoff + 32 <= base_end:
                fileset_entries.append((base_off + fs_fileoff, entry_name))

        cursor += cmdsize

    children = []
    for child_off, child_name in fileset_entries:
        if struct.unpack_from("<I", data, child_off)[0] == MH_MAGIC_64:
            child_res = _parse_fileset_child(data, base_off, base_end - base_off, child_off, child_name, seen_images)
            if child_res:
                children.append(child_res)

    return {
        "image": image_label,
        "offset": img_offset,
        "size": img_size,
        "cputype": cputype,
        "cpusubtype": cpusubtype,
        "filetype": filetype,
        "eligible": eligible,
        "is_arm64e": is_arm64e,
        "has_code_signature": has_code_signature,
        "sections": sections,
        "data_in_code": data_in_code,
        "children": children,
    }


def _parse_fileset_child(
    data: bytes | bytearray,
    container_offset: int,
    container_size: int,
    child_offset: int,
    child_label: str,
    seen_images: set[int],
) -> dict | None:
    if child_offset in seen_images or child_offset + 32 > container_offset + container_size:
        return None
    seen_images.add(child_offset)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, _flags, _res = struct.unpack_from(
        "<8I", data, child_offset
    )
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        return None
    sections: list[dict] = []
    data_in_code: list[tuple[int, int]] = []
    cursor = child_offset + 32
    end_cmds = min(cursor + sizeofcmds, container_offset + container_size)
    for _ in range(ncmds):
        if cursor + 8 > end_cmds:
            break
        cmd, cmdsize = struct.unpack_from("<II", data, cursor)
        if cmdsize < 8 or cursor + cmdsize > end_cmds:
            break
        if cmd == LC_SEGMENT_64 and cmdsize >= 72:
            segname = _cstr(data[cursor + 8 : cursor + 24])
            _vmaddr, _vmsize, _fileoff, _filesize, maxprot, initprot, nsects, _sf = struct.unpack_from(
                "<QQQQIIII", data, cursor + 24
            )
            seg_exec = bool((initprot & VM_PROT_EXECUTE) or (maxprot & VM_PROT_EXECUTE))
            sec_cursor = cursor + 72
            for _s in range(nsects):
                if sec_cursor + 80 > cursor + cmdsize:
                    break
                sectname = _cstr(data[sec_cursor : sec_cursor + 16])
                s_segname = _cstr(data[sec_cursor + 16 : sec_cursor + 32])
                s_addr, s_size, s_offset, _al, _ro, _nr, s_flags = struct.unpack_from(
                    "<QQIIIII", data, sec_cursor + 32
                )
                sec_cursor += 80
                stype = s_flags & SECTION_TYPE_MASK
                if stype in (S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL) or s_size < 4 or s_offset == 0:
                    continue
                is_instr = bool(s_flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
                if seg_exec and ((s_segname, sectname) in EXEC_SECTIONS or is_instr):
                    abs_off = container_offset + s_offset
                    if abs_off + s_size <= container_offset + container_size:
                        sections.append({
                            "image": child_label,
                            "segname": s_segname,
                            "sectname": sectname,
                            "fileoff": abs_off,
                            "size": s_size,
                            "vmaddr": s_addr,
                        })
        elif cmd == LC_DATA_IN_CODE and cmdsize >= 16:
            dataoff, datasize = struct.unpack_from("<II", data, cursor + 8)
            if datasize > 0 and container_offset + dataoff + datasize <= container_offset + container_size:
                for pos in range(container_offset + dataoff, container_offset + dataoff + datasize - 7, 8):
                    d_off, d_len, _d_kind = struct.unpack_from("<IHH", data, pos)
                    if d_len > 0:
                        data_in_code.append((child_offset + d_off, child_offset + d_off + d_len))
        cursor += cmdsize
    return {
        "image": child_label,
        "offset": child_offset,
        "cputype": cputype,
        "cpusubtype": cpusubtype,
        "filetype": filetype,
        "sections": sections,
        "data_in_code": data_in_code,
    }


def _collect_slices(data: bytes | bytearray, *, allow_arm64: bool) -> tuple[str, list[dict]]:
    if len(data) < 32:
        raise ValueError(f"File too small ({len(data)} bytes) to be a Mach-O or universal binary")

    seen: set[int] = set()

    # Check Dyld Shared Cache header (primary cache OR split .01/.02/.symbols subcache)
    if data[:7] == DYLD_CACHE_PREFIX and b"arm64e" in data[:16]:
        # dyld_cache_header: mappingOffset @ +16, mappingCount @ +20, imagesOffsetOld @ +24, imagesCountOld @ +28
        if len(data) < 48:
            raise ValueError("Truncated dyld shared cache header")
        map_off, map_cnt, img_off, img_cnt = struct.unpack_from("<IIII", data, 16)
        # Modern iOS 15+ / iPadOS 26-27 / macOS 27 dyld shared caches zero imagesOffsetOld/imagesCountOld
        # and store imagesOffset/imagesCount at header offset 0x1c0/0x1c4 (dyld_cache_format.h).
        if img_cnt == 0 and map_off >= 0x1C8 and len(data) >= 0x1C8:
            img_off, img_cnt = struct.unpack_from("<II", data, 0x1C0)
        mappings = []
        for i in range(map_cnt):
            mo = map_off + i * 32
            if mo + 32 > len(data):
                break
            m_addr, m_size, m_foff, m_maxp, m_initp = struct.unpack_from("<QQQII", data, mo)
            mappings.append((m_addr, m_size, m_foff, m_maxp, m_initp))

        def vm_to_file(va: int) -> int | None:
            for m_addr, m_size, m_foff, _mp, _ip in mappings:
                if m_addr <= va < m_addr + m_size:
                    return m_foff + (va - m_addr)
            return None

        slices = []
        if img_cnt > 0:
            for i in range(img_cnt):
                io = img_off + i * 32
                if io + 32 > len(data):
                    break
                img_addr, _mtime, _inode, path_off, _pad = struct.unpack_from("<QQQII", data, io)
                foff = vm_to_file(img_addr)
                if foff is None or foff + 32 > len(data):
                    continue
                if struct.unpack_from("<I", data, foff)[0] != MH_MAGIC_64:
                    continue
                name = _cstr(data[path_off : path_off + 256]) if path_off < len(data) else f"dsc_img_{i}"
                slices.append(_parse_macho64_image(data, foff, len(data) - foff, allow_arm64=allow_arm64,
                                                   image_label=name, seen_images=seen, data_base_offset=0))
            return "dyld_shared_cache", slices

        # Split subcache (.01/.02/.symbols): images live in primary cache, so inspect executable mappings directly.
        exec_sections = []
        for idx, (m_addr, m_size, m_foff, m_maxp, m_initp) in enumerate(mappings):
            if not ((m_initp & VM_PROT_EXECUTE) or (m_maxp & VM_PROT_EXECUTE)):
                continue
            if m_size < 4 or m_foff + m_size > len(data):
                continue
            # If the executable mapping contains page-aligned Mach-O 64 headers, parse them for LC_DATA_IN_CODE!
            found_embedded = False
            for scan_off in range(m_foff, m_foff + m_size - 31, 4096):
                if struct.unpack_from("<I", data, scan_off)[0] == MH_MAGIC_64:
                    cputype = struct.unpack_from("<I", data, scan_off + 4)[0]
                    if cputype == CPU_TYPE_ARM64:
                        try:
                            slices.append(_parse_macho64_image(
                                data, scan_off, len(data) - scan_off, allow_arm64=allow_arm64,
                                image_label=f"subcache_img@{scan_off:#x}", seen_images=seen, data_base_offset=0
                            ))
                            found_embedded = True
                        except ValueError:
                            pass
            if not found_embedded:
                # Skip subcache header page at file offset 0 (dyld_cache_header + mappings live before code)
                code_start = m_foff
                if code_start == 0:
                    hdr_end = (map_off + map_cnt * 32 + 15) & ~15
                    code_start = min(m_foff + m_size, hdr_end)
                code_len = (m_foff + m_size) - code_start
                if code_len >= 4:
                    exec_sections.append({
                        "image": f"subcache_map[{idx}]",
                        "segname": "__TEXT",
                        "sectname": "__text",
                        "fileoff": code_start,
                        "size": code_len,
                        "vmaddr": m_addr + (code_start - m_foff),
                    })
        if exec_sections:
            slices.append({
                "image": "dyld_subcache",
                "offset": 0,
                "size": len(data),
                "cputype": CPU_TYPE_ARM64,
                "cpusubtype": CPU_SUBTYPE_ARM64E,
                "filetype": 0,
                "eligible": True,
                "is_arm64e": True,
                "has_code_signature": False,
                "sections": exec_sections,
                "data_in_code": [],
                "children": [],
            })
        if not slices:
            return "dyld_shared_subcache_symbols", []
        return "dyld_shared_subcache", slices

    magic_be = struct.unpack_from(">I", data, 0)[0]
    if magic_be in (FAT_MAGIC, FAT_MAGIC_64):
        nfat = struct.unpack_from(">I", data, 4)[0]
        if nfat == 0 or nfat > 32:
            raise ValueError(f"Invalid universal Mach-O slice count: {nfat}")
        slices = []
        is_fat64 = magic_be == FAT_MAGIC_64
        entry_sz = 32 if is_fat64 else 20
        if 8 + nfat * entry_sz > len(data):
            raise ValueError("Truncated universal Mach-O fat_arch table")
        for i in range(nfat):
            pos = 8 + i * entry_sz
            if is_fat64:
                cputype, cpusubtype, s_off, s_size, _align, _res = struct.unpack_from(">IIQQII", data, pos)
            else:
                cputype, cpusubtype, s_off, s_size, _align = struct.unpack_from(">IIIII", data, pos)
            if s_off + s_size > len(data):
                raise ValueError(f"Fat slice {i} exceeds file bounds")
            if cputype != CPU_TYPE_ARM64:
                slices.append({
                    "image": f"fat[{i}]",
                    "offset": s_off,
                    "size": s_size,
                    "cputype": cputype,
                    "cpusubtype": cpusubtype,
                    "eligible": False,
                    "is_arm64e": False,
                    "has_code_signature": False,
                    "sections": [],
                    "data_in_code": [],
                    "children": [],
                })
                continue
            slices.append(_parse_macho64_image(data, s_off, s_size, allow_arm64=allow_arm64,
                                               image_label=f"fat[{i}]", seen_images=seen))
        return ("fat64" if is_fat64 else "fat32"), slices

    magic_le = struct.unpack_from("<I", data, 0)[0]
    if magic_le == MH_MAGIC_64:
        return "macho64", [
            _parse_macho64_image(data, 0, len(data), allow_arm64=allow_arm64, image_label="thin", seen_images=seen)
        ]

    raise ValueError(f"Unrecognized binary format (magic_le={magic_le:#x}, magic_be={magic_be:#x})")


# ============================================================================
# 6. Core Rewriter & Verifier Engine
# ============================================================================

def scan_code_section(
    buf: bytearray,
    fileoff: int,
    size: int,
    *,
    data_in_code_abs: list[tuple[int, int]],
    scan_ldr_literals: bool = True,
    mutate: bool = True,
) -> dict:
    """Scan and optionally rewrite one executable section in `buf[fileoff : fileoff + size]`."""
    sec_end = fileoff + size
    view = memoryview(buf)[fileoff:sec_end]

    # Build section-relative excluded ranges:
    #   1. LC_DATA_IN_CODE entries overlapping this section
    rel_dic: list[tuple[int, int]] = []
    for ds, de in data_in_code_abs:
        cs = max(ds, fileoff)
        ce = min(de, sec_end)
        if ce > cs:
            rel_dic.append((cs - fileoff, ce - fileoff))

    #   2. UniXNU emit_prelink.py known inline literal pools (full SHA-256 verified)
    known_pools = find_known_literal_pools(view)
    rel_known = [(s, e) for s, e, _label in known_pools]

    base_excluded = merge_intervals(rel_dic + rel_known)

    #   3. PC-relative LDR (literal) target spans
    rel_ldr = find_ldr_literal_targets(view, base_excluded) if scan_ldr_literals else []
    all_excluded = merge_intervals(base_excluded + rel_ldr)

    rewritten_ops: Counter[str] = Counter()
    fallback_ops: Counter[str] = Counter()
    hint_ops: Counter[str] = Counter()
    instructions_scanned = 0
    words_excluded = 0

    for rel_off in range(0, size - 3, 4):
        if offset_in_intervals(rel_off, all_excluded):
            words_excluded += 1
            continue
        instructions_scanned += 1
        (word,) = struct.unpack_from("<I", buf, fileoff + rel_off)
        new_word, status, mnemonic = decode_and_rewrite_word(word)
        if status == "rewritten":
            rewritten_ops[mnemonic] += 1
            if mutate:
                struct.pack_into("<I", buf, fileoff + rel_off, new_word)
        elif status == "fallback":
            fallback_ops[mnemonic] += 1
        elif status == "hint_nop_native":
            hint_ops[mnemonic] += 1

    return {
        "instructions_scanned": instructions_scanned,
        "words_excluded": words_excluded,
        "data_in_code_ranges": len(rel_dic),
        "known_literal_pools": [
            {"offset": fileoff + s, "size": e - s, "label": label} for s, e, label in known_pools
        ],
        "ldr_literal_ranges": len(rel_ldr),
        "excluded_intervals_abs": [(fileoff + s, fileoff + e) for s, e in all_excluded],
        "rewritten_total": sum(rewritten_ops.values()),
        "fallback_total": sum(fallback_ops.values()),
        "hint_nop_native_total": sum(hint_ops.values()),
        "rewritten_by_opcode": dict(sorted(rewritten_ops.items())),
        "fallback_by_opcode": dict(sorted(fallback_ops.items())),
        "hint_by_opcode": dict(sorted(hint_ops.items())),
    }


def rewrite_macho_bytes(
    data: bytes,
    *,
    allow_arm64: bool = False,
    scan_ldr_literals: bool = True,
    dry_run: bool = False,
    verify: bool = False,
) -> tuple[bytes, dict]:
    """Parse and rewrite an ARM64e thin/fat/fileset Mach-O (or shared cache) in memory."""
    buf = bytearray(data)
    container_kind, slices = _collect_slices(buf, allow_arm64=allow_arm64)

    total_rewritten: Counter[str] = Counter()
    total_fallback: Counter[str] = Counter()
    total_hint: Counter[str] = Counter()
    total_scanned = 0
    total_excluded_words = 0
    total_dic_ranges = 0
    total_ldr_ranges = 0
    known_pools_all: list[dict] = []
    section_reports: list[dict] = []
    all_excluded_abs: list[tuple[int, int]] = []
    seen_section_ranges: set[tuple[int, int]] = set()
    eligible_slices = 0
    has_code_signature = False

    for sl in slices:
        if sl.get("has_code_signature"):
            has_code_signature = True
        if not sl.get("eligible"):
            continue
        eligible_slices += 1

        dic_abs = list(sl["data_in_code"])
        # Scan child fileset sections BEFORE any outer aggregate segment (e.g. outer __TEXT_EXEC nsects==0)
        # so per-kext stats accurately reflect each child and already-covered ranges are not double-counted.
        child_sections = []
        for child in sl.get("children", []):
            dic_abs.extend(child["data_in_code"])
            child_sections.extend(child["sections"])
        all_sections = child_sections + list(sl["sections"])
        dic_abs = merge_intervals(dic_abs)

        for sec in all_sections:
            key = (sec["fileoff"], sec["size"])
            if key in seen_section_ranges:
                continue
            seen_section_ranges.add(key)
            srep = scan_code_section(
                buf,
                sec["fileoff"],
                sec["size"],
                data_in_code_abs=dic_abs,
                scan_ldr_literals=scan_ldr_literals,
                mutate=not dry_run,
            )
            total_scanned += srep["instructions_scanned"]
            total_excluded_words += srep["words_excluded"]
            total_dic_ranges += srep["data_in_code_ranges"]
            total_ldr_ranges += srep["ldr_literal_ranges"]
            total_rewritten.update(srep["rewritten_by_opcode"])
            total_fallback.update(srep["fallback_by_opcode"])
            total_hint.update(srep["hint_by_opcode"])
            known_pools_all.extend(srep["known_literal_pools"])
            all_excluded_abs.extend(srep["excluded_intervals_abs"])
            section_reports.append({
                "image": sec["image"],
                "segment": sec["segname"],
                "section": sec["sectname"],
                "fileoff": sec["fileoff"],
                "size": sec["size"],
                "instructions_scanned": srep["instructions_scanned"],
                "words_excluded": srep["words_excluded"],
                "rewritten": srep["rewritten_total"],
                "fallback": srep["fallback_total"],
                "hint_nop_native": srep["hint_nop_native_total"],
            })

    out_bytes = bytes(buf)
    verified = False
    if verify and dry_run:
        if sum(total_rewritten.values()) != 0:
            raise RuntimeError(
                f"Verification failed: {sum(total_rewritten.values())} unrewritten PAC instructions found!"
            )
        verified = True
    elif verify and not dry_run:
        # 1. Verify every excluded data/literal-pool byte is bit-identical to the original input
        for s, e in merge_intervals(all_excluded_abs):
            if out_bytes[s:e] != data[s:e]:
                raise RuntimeError(f"Verification failed: excluded data range [{s:#x}, {e:#x}) was modified!")
        # 2. Verify idempotency: second scan must find 0 remaining rewritable PAC instructions
        _, recheck = rewrite_macho_bytes(
            out_bytes,
            allow_arm64=allow_arm64,
            scan_ldr_literals=scan_ldr_literals,
            dry_run=True,
            verify=False,
        )
        if recheck["rewritten_total"] != 0:
            raise RuntimeError(
                f"Verification failed: {recheck['rewritten_total']} rewritable PAC instructions remain!"
            )
        if recheck["fallback_total"] != sum(total_fallback.values()):
            raise RuntimeError("Verification failed: fallback instruction count changed after rewrite!")
        verified = True

    rewritten_ldapr_total = sum(v for k, v in total_rewritten.items() if k in LDAPR_MNEMONICS)
    rewritten_pstate_total = sum(v for k, v in total_rewritten.items() if k in PSTATE_MNEMONICS)
    rewritten_total_sum = sum(total_rewritten.values())
    rewritten_pac_total = rewritten_total_sum - rewritten_ldapr_total - rewritten_pstate_total

    report = {
        "container": container_kind,
        "input_size": len(data),
        "input_sha256": hashlib.sha256(data).hexdigest(),
        "output_sha256": hashlib.sha256(out_bytes).hexdigest(),
        "dry_run": dry_run,
        "verified": verified,
        "slices_total": len(slices),
        "slices_eligible": eligible_slices,
        "sections_scanned": len(section_reports),
        "has_code_signature": has_code_signature,
        "instructions_scanned": total_scanned,
        "words_excluded": total_excluded_words,
        "data_in_code_ranges": total_dic_ranges,
        "ldr_literal_ranges": total_ldr_ranges,
        "known_literal_pools": known_pools_all,
        "rewritten_total": rewritten_total_sum,
        "rewritten_pac_total": rewritten_pac_total,
        "rewritten_ldapr_total": rewritten_ldapr_total,
        "rewritten_pstate_total": rewritten_pstate_total,
        "fallback_total": sum(total_fallback.values()),
        "hint_nop_native_total": sum(total_hint.values()),
        "rewritten_by_opcode": dict(sorted(total_rewritten.items())),
        "fallback_by_opcode": dict(sorted(total_fallback.items())),
        "hint_by_opcode": dict(sorted(total_hint.items())),
        "sections": section_reports,
    }
    return out_bytes, report


def _assert_not_readonly_woa(path: Path) -> None:
    resolved = path.resolve()
    woa_root = Path("/run/media/eslam/linux/woa").resolve()
    if resolved == woa_root or woa_root in resolved.parents:
        raise PermissionError(f"Refusing to write inside read-only reference directory: {resolved}")


def rewrite_macho_file(
    src: Path,
    dst: Path | None = None,
    *,
    in_place: bool = False,
    dry_run: bool = False,
    verify: bool = False,
    allow_arm64: bool = False,
    scan_ldr_literals: bool = True,
) -> dict:
    """Rewrite a Mach-O file from disk (or dry-run inspect it) and return its report."""
    raw = src.read_bytes()
    out_bytes, report = rewrite_macho_bytes(
        raw,
        allow_arm64=allow_arm64,
        scan_ldr_literals=scan_ldr_literals,
        dry_run=dry_run,
        verify=verify,
    )
    report["input_path"] = str(src)

    if not dry_run:
        target = src if in_place else dst
        if target is None:
            raise ValueError("Either --output, --in-place, or --dry-run must be specified")
        _assert_not_readonly_woa(target)
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(prefix=f".{target.name}.", dir=str(target.parent))
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(out_bytes)
            os.replace(tmp_name, target)
        except Exception:
            if os.path.exists(tmp_name):
                os.unlink(tmp_name)
            raise
        if verify:
            # Re-read from disk to verify atomic write integrity
            disk_bytes = target.read_bytes()
            if disk_bytes != out_bytes:
                raise RuntimeError(f"Disk readback mismatch on {target}")
        report["output_path"] = str(target)

    return report


def _format_human_summary(rep: dict, show_stats: bool) -> str:
    mode = "DRY-RUN" if rep["dry_run"] else ("VERIFIED" if rep["verified"] else "OK")
    lines = [
        f"[arm64e-pac] {mode}: {rep.get('input_path', '<bytes>')} "
        f"({rep['container']}, slices={rep['slices_eligible']}/{rep['slices_total']}, "
        f"sections={rep['sections_scanned']}, insns={rep['instructions_scanned']}, "
        f"excluded_words={rep['words_excluded']}, "
        f"rewritten={rep['rewritten_total']} "
        f"[pac={rep['rewritten_pac_total']}, ldapr={rep['rewritten_ldapr_total']}, pstate={rep['rewritten_pstate_total']}], "
        f"fallback={rep['fallback_total']}, hint_native={rep['hint_nop_native_total']})"
    ]
    if show_stats:
        if rep["rewritten_by_opcode"]:
            lines.append("  rewritten: " + ", ".join(f"{k}={v}" for k, v in rep["rewritten_by_opcode"].items()))
        if rep["fallback_by_opcode"]:
            lines.append("  fallback : " + ", ".join(f"{k}={v}" for k, v in rep["fallback_by_opcode"].items()))
        if rep["hint_by_opcode"]:
            lines.append("  hint_nop : " + ", ".join(f"{k}={v}" for k, v in rep["hint_by_opcode"].items()))
        lines.append(
            f"  data_guards: data_in_code={rep['data_in_code_ranges']}, "
            f"known_pools={len(rep['known_literal_pools'])}, ldr_literals={rep['ldr_literal_ranges']}"
        )
        if rep["has_code_signature"]:
            lines.append("  note: LC_CODE_SIGNATURE present — re-sign image before deployment if modified")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Tier 1 offline static ARM64e Mach-O / Prelink PAC rewriter for SM8250 (ARMv8.2-A)."
    )
    ap.add_argument("input", type=Path, help="Input ARM64e Mach-O, universal binary, fileset, or shared cache")
    ap.add_argument("-o", "--output", type=Path, default=None, help="Output file path")
    ap.add_argument("--in-place", action="store_true", help="Atomically rewrite the input file in place")
    ap.add_argument("--dry-run", action="store_true", help="Analyze and count rewrites without modifying files")
    ap.add_argument("--stats", action="store_true", help="Print detailed per-opcode and data-guard breakdown")
    ap.add_argument("--verify", action="store_true", help="Verify zero remaining rewritable PAC ops and data integrity")
    ap.add_argument("--json", action="store_true", dest="as_json", help="Emit machine-readable JSON report")
    ap.add_argument("--allow-arm64", action="store_true", help="Also scan CPU_SUBTYPE_ARM64_ALL/V8 slices/prelinks")
    ap.add_argument(
        "--no-ldr-literal-scan",
        action="store_true",
        help="Disable PC-relative LDR (literal) target exclusion (keeps LC_DATA_IN_CODE and MATH_LITERAL_POOLS)",
    )
    args = ap.parse_args(argv)

    if not args.dry_run and not args.in_place and args.output is None:
        if args.stats or args.verify:
            args.dry_run = True
        else:
            ap.error("Specify -o OUTPUT, --in-place, or --dry-run (or --stats)")

    if args.in_place and args.output is not None:
        ap.error("--in-place and --output are mutually exclusive")

    try:
        report = rewrite_macho_file(
            args.input,
            args.output,
            in_place=args.in_place,
            dry_run=args.dry_run,
            verify=args.verify,
            allow_arm64=args.allow_arm64,
            scan_ldr_literals=not args.no_ldr_literal_scan,
        )
    except (ValueError, RuntimeError, PermissionError, FileNotFoundError) as exc:
        print(f"[arm64e-pac] FAIL: {exc}", file=sys.stderr)
        return 1

    if args.as_json:
        print(json.dumps(report, indent=2))
    else:
        print(_format_human_summary(report, args.stats))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
