#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exhaustive test suite for Tier 1 Offline Static ARM64e PAC Rewriter (`scripts/rewrite-arm64e-pac.py`)."""
from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT_PATH = Path(__file__).resolve().parent / "rewrite-arm64e-pac.py"
SPEC = importlib.util.spec_from_file_location("rewrite_arm64e_pac", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


# ============================================================================
# ARM64 Instruction Encoding Helpers for Tests
# ============================================================================

def enc_ldraa(m_key: int, byte_off: int, w_bit: int, rn: int, rt: int) -> int:
    assert byte_off % 8 == 0 and -4096 <= byte_off <= 4088
    simm10 = byte_off // 8
    raw10 = simm10 & 0x3FF
    s_bit = (raw10 >> 9) & 1
    imm9 = raw10 & 0x1FF
    return (
        0xF8200400
        | ((m_key & 1) << 23)
        | (s_bit << 22)
        | (imm9 << 12)
        | ((w_bit & 1) << 11)
        | ((rn & 31) << 5)
        | (rt & 31)
    )


def enc_ldr_uoff(byte_off: int, rn: int, rt: int) -> int:
    assert byte_off % 8 == 0 and 0 <= byte_off <= 32760
    return 0xF9400000 | ((byte_off >> 3) << 10) | ((rn & 31) << 5) | (rt & 31)


def enc_ldur(byte_off: int, rn: int, rt: int) -> int:
    assert -256 <= byte_off <= 255
    return 0xF8400000 | ((byte_off & 0x1FF) << 12) | ((rn & 31) << 5) | (rt & 31)


def enc_ldr_pre(byte_off: int, rn: int, rt: int) -> int:
    assert -256 <= byte_off <= 255
    return 0xF8400C00 | ((byte_off & 0x1FF) << 12) | ((rn & 31) << 5) | (rt & 31)


def enc_ldr_literal_x(delta_bytes: int, rt: int) -> int:
    assert delta_bytes % 4 == 0
    imm19 = (delta_bytes >> 2) & 0x7FFFF
    return 0x58000000 | (imm19 << 5) | (rt & 31)


def pack_words(words: list[int]) -> bytes:
    return b"".join(struct.pack("<I", w) for w in words)


# ============================================================================
# Synthetic Mach-O 64 / Fat / Fileset Builders
# ============================================================================

def build_macho64(
    sections_spec: list[tuple[str, str, bytes, int]],
    *,
    cputype: int = MOD.CPU_TYPE_ARM64,
    cpusubtype: int = MOD.CPU_SUBTYPE_ARM64E,
    filetype: int = 2,
    data_in_code_rel_to_sec0: list[tuple[int, int, int]] | None = None,
    include_code_sig: bool = False,
) -> tuple[bytes, list[int]]:
    """Build a valid 64-bit Mach-O binary; returns (bytes, section_file_offsets)."""
    # Group each section into its own LC_SEGMENT_64 (72 + 80 = 152 bytes each)
    ncmds = len(sections_spec)
    sizeofcmds = len(sections_spec) * 152
    if data_in_code_rel_to_sec0:
        ncmds += 1
        sizeofcmds += 16
    if include_code_sig:
        ncmds += 1
        sizeofcmds += 16

    body_start = (32 + sizeofcmds + 15) & ~15
    sec_offsets: list[int] = []
    body = bytearray()
    for _seg, _sec, payload, _flags in sections_spec:
        while (body_start + len(body)) & 15:
            body.append(0)
        sec_offsets.append(body_start + len(body))
        body.extend(payload)

    dic_off = 0
    dic_size = 0
    if data_in_code_rel_to_sec0:
        while (body_start + len(body)) & 7:
            body.append(0)
        dic_off = body_start + len(body)
        for rel_off, length, kind in data_in_code_rel_to_sec0:
            body.extend(struct.pack("<IHH", sec_offsets[0] + rel_off, length, kind))
        dic_size = len(data_in_code_rel_to_sec0) * 8

    cmds = bytearray()
    for idx, (segname, sectname, payload, sflags) in enumerate(sections_spec):
        foff = sec_offsets[idx]
        vmaddr = 0x100000000 + foff
        seg_hdr = struct.pack(
            "<II16sQQQQIIII",
            MOD.LC_SEGMENT_64,
            152,
            segname.encode("ascii").ljust(16, b"\x00"),
            vmaddr,
            len(payload),
            foff,
            len(payload),
            5,  # maxprot RX
            5,  # initprot RX
            1,  # nsects
            0,
        )
        sec_hdr = struct.pack(
            "<16s16sQQIIIIIIII",
            sectname.encode("ascii").ljust(16, b"\x00"),
            segname.encode("ascii").ljust(16, b"\x00"),
            vmaddr,
            len(payload),
            foff,
            4,
            0,
            0,
            sflags,
            0,
            0,
            0,
        )
        cmds.extend(seg_hdr)
        cmds.extend(sec_hdr)

    if data_in_code_rel_to_sec0:
        cmds.extend(struct.pack("<IIII", MOD.LC_DATA_IN_CODE, 16, dic_off, dic_size))
    if include_code_sig:
        cmds.extend(struct.pack("<IIII", MOD.LC_CODE_SIGNATURE, 16, body_start + len(body), 0))

    mh = struct.pack("<8I", MOD.MH_MAGIC_64, cputype, cpusubtype, filetype, ncmds, sizeofcmds, 0, 0)
    pad = b"\x00" * (body_start - len(mh) - len(cmds))
    return bytes(mh + cmds + pad + body), sec_offsets


def build_fat32(slices: list[tuple[int, int, bytes]]) -> bytes:
    header_sz = 8 + 20 * len(slices)
    cursor = (header_sz + 4095) & ~4095
    arch_entries = bytearray()
    out = bytearray(cursor)
    for cputype, cpusubtype, blob in slices:
        while len(out) < cursor:
            out.append(0)
        off = len(out)
        out.extend(blob)
        arch_entries.extend(struct.pack(">IIIII", cputype, cpusubtype, off, len(blob), 12))
        cursor = (len(out) + 4095) & ~4095
    out[:8] = struct.pack(">II", MOD.FAT_MAGIC, len(slices))
    out[8 : 8 + len(arch_entries)] = arch_entries
    return bytes(out)


def build_fileset(child_code: bytes, child_dic_rel: list[tuple[int, int, int]] | None = None) -> tuple[bytes, int]:
    """Build a synthetic MH_FILESET containing one embedded kext with __TEXT_EXEC,__text."""
    # Container header: 32 B + 1 LC_FILESET_ENTRY (48 B) = 80 B -> pad to 256 B
    child_off = 256
    # Child header: 32 B + LC_SEGMENT_64(__TEXT_EXEC, 152 B) + optional LC_DATA_IN_CODE (16 B)
    child_ncmds = 2 if child_dic_rel else 1
    child_sizeofcmds = 152 + (16 if child_dic_rel else 0)
    code_off = (child_off + 32 + child_sizeofcmds + 15) & ~15

    dic_off = 0
    dic_sz = 0
    dic_blob = b""
    if child_dic_rel:
        dic_off = (code_off + len(child_code) + 7) & ~7
        dic_entries = bytearray()
        for rel_off, length, kind in child_dic_rel:
            # Relative to child Mach-O start
            dic_entries.extend(struct.pack("<IHH", (code_off - child_off) + rel_off, length, kind))
        dic_blob = bytes(dic_entries)
        dic_sz = len(dic_blob)

    total_len = (dic_off + dic_sz) if child_dic_rel else (code_off + len(child_code))
    buf = bytearray(total_len)

    # Outer MH_FILESET (filetype = 0xC)
    struct.pack_into("<8I", buf, 0, MOD.MH_MAGIC_64, MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64E, 0xC, 1, 48, 0, 0)
    entry_name = b"com.apple.kext.test\x00"
    struct.pack_into("<IIQQII", buf, 32, MOD.LC_FILESET_ENTRY, 48, 0xFFFFFE0007000000, child_off, 32, 0)
    buf[64 : 64 + len(entry_name)] = entry_name

    # Child Mach-O at child_off (section offset is container-relative, matching real Apple filesets!)
    struct.pack_into(
        "<8I", buf, child_off, MOD.MH_MAGIC_64, MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64E, 0xB,
        child_ncmds, child_sizeofcmds, 0, 0,
    )
    seg_off = child_off + 32
    struct.pack_into(
        "<II16sQQQQIIII", buf, seg_off,
        MOD.LC_SEGMENT_64, 152, b"__TEXT_EXEC".ljust(16, b"\x00"),
        0xFFFFFE0007000000 + code_off, len(child_code), code_off, len(child_code), 5, 5, 1, 0,
    )
    struct.pack_into(
        "<16s16sQQIIIIIIII", buf, seg_off + 72,
        b"__text".ljust(16, b"\x00"), b"__TEXT_EXEC".ljust(16, b"\x00"),
        0xFFFFFE0007000000 + code_off, len(child_code), code_off, 4, 0, 0, MOD.S_ATTR_PURE_INSTRUCTIONS, 0, 0, 0,
    )
    if child_dic_rel:
        struct.pack_into("<IIII", buf, seg_off + 152, MOD.LC_DATA_IN_CODE, 16, dic_off, dic_sz)
        buf[dic_off : dic_off + dic_sz] = dic_blob

    buf[code_off : code_off + len(child_code)] = child_code
    return bytes(buf), code_off


# ============================================================================
# Unit Tests
# ============================================================================

class TestInstructionRewriter(unittest.TestCase):
    def test_all_dp1_pac_aut_xpac_to_nop(self):
        for base, name in MOD.DP1_TWO_REG_OPS.items():
            for rd, rn in ((0, 1), (16, 17), (30, 31)):
                w = base | (rn << 5) | rd
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (MOD.ARM64_NOP, "rewritten", name))

        for base, name in MOD.DP1_ONE_REG_OPS.items():
            for rd in (0, 16, 17, 30):
                w = base | rd
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (MOD.ARM64_NOP, "rewritten", name))

    def test_branch_and_return_rewrites(self):
        self.assertEqual(MOD.decode_and_rewrite_word(0xD65F0BFF), (MOD.ARM64_RET, "rewritten", "retaa"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD65F0FFF), (MOD.ARM64_RET, "rewritten", "retab"))

        for base, (name, target_base) in MOD.BRANCH_ZERO_MOD_OPS.items():
            for rn in (0, 8, 16, 30):
                w = base | (rn << 5)
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (target_base | (rn << 5), "rewritten", name))

        for base, (name, target_base) in MOD.BRANCH_REG_MOD_OPS.items():
            for rn, rm in ((1, 2), (16, 17), (30, 31)):
                w = base | (rn << 5) | rm
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (target_base | (rn << 5), "rewritten", name))

    def test_ldraa_ldrab_exact_bounds(self):
        for m_key, name in ((0, "ldraa"), (1, "ldrab")):
            # W=0, non-negative [0, +4088] -> LDR unsigned imm12
            for off in (0, 8, 248, 256, 2048, 4088):
                w = enc_ldraa(m_key, off, 0, 16, 8)
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (enc_ldr_uoff(off, 16, 8), "rewritten", name))

            # W=0, negative [-256, -8] -> LDUR signed imm9
            for off in (-8, -16, -248, -256):
                w = enc_ldraa(m_key, off, 0, 31, 0)  # Rn=SP
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (enc_ldur(off, 31, 0), "rewritten", name))

            # W=0, negative < -256 -> strictly fallback (cannot encode in LDUR)
            for off in (-264, -512, -4096):
                w = enc_ldraa(m_key, off, 0, 1, 2)
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (w, "fallback", f"{name}_oob"))

            # W=1 (pre-index !), [-256, +248] -> LDR pre-index simm9
            for off in (-256, -8, 0, 8, 248):
                w = enc_ldraa(m_key, off, 1, 31, 30)  # SP base, X30 dest
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (enc_ldr_pre(off, 31, 30), "rewritten", f"{name}_pre"))

            # W=1, out-of-range (< -256 or > +248) -> strictly fallback
            for off in (-4096, -264, 256, 4088):
                w = enc_ldraa(m_key, off, 1, 5, 6)
                nw, st, mn = MOD.decode_and_rewrite_word(w)
                self.assertEqual((nw, st, mn), (w, "fallback", f"{name}_pre_oob"))

            # W=1, constrained-unpredictable Rn == Rt && Rn != 31 -> strictly fallback
            w_unpred = enc_ldraa(m_key, 8, 1, 5, 5)
            self.assertEqual(MOD.decode_and_rewrite_word(w_unpred), (w_unpred, "fallback", f"{name}_pre_oob"))
            # W=1, Rn == 31 (SP) && Rt == 31 (XZR) IS valid -> rewritten!
            w_sp_xzr = enc_ldraa(m_key, -16, 1, 31, 31)
            self.assertEqual(
                MOD.decode_and_rewrite_word(w_sp_xzr),
                (enc_ldr_pre(-16, 31, 31), "rewritten", f"{name}_pre"),
            )

    def test_armv83_lrcpc_and_armv84_pstate_rewrites(self):
        # FEAT_LRCPC: LDAPRB/LDAPRH/LDAPR32/LDAPR64 -> LDARB/LDARH/LDAR32/LDAR64 (incl. SP/WZR/XZR)
        lrcpc_cases = [
            (0x38BFC000, 0x08DFFC00, "ldaprb"),
            (0x78BFC000, 0x48DFFC00, "ldaprh"),
            (0xB8BFC000, 0x88DFFC00, "ldapr32"),
            (0xF8BFC000, 0xC8DFFC00, "ldapr64"),
        ]
        for src_base, dst_base, name in lrcpc_cases:
            for rn, rt in ((0, 0), (1, 31), (31, 0), (31, 31), (19, 20)):
                w = src_base | (rn << 5) | rt
                want = dst_base | (rn << 5) | rt
                self.assertEqual(MOD.decode_and_rewrite_word(w), (want, "rewritten", name))

        # FEAT_DIT / FEAT_SSBS PSTATE immediate forms (all 16 CRm values 0..15) -> NOP
        for crm in range(16):
            w_ssbs = 0xD503403F | (crm << 8)
            w_dit = 0xD503405F | (crm << 8)
            self.assertEqual(MOD.decode_and_rewrite_word(w_ssbs), (MOD.ARM64_NOP, "rewritten", "msr_ssbs_imm"))
            self.assertEqual(MOD.decode_and_rewrite_word(w_dit), (MOD.ARM64_NOP, "rewritten", "msr_dit_imm"))

        # Other PSTATE immediates (e.g. DAIFSet=0xD50341DF, SPSel=0xD50041BF, PAN=0xD500419F) must stay UNCHANGED!
        for w in (0xD50341DF, 0xD50341FF, 0xD50041BF, 0xD500419F, 0xD503417F):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "unchanged", ""))

    def test_armv83_fcma_armv84_flagm_and_sysreg_fallbacks(self):
        # FEAT_FlagM: CFINV, RMIF, SETF8, SETF16 -> fallback (untouched)
        self.assertEqual(MOD.decode_and_rewrite_word(0xD500401F), (0xD500401F, "fallback", "cfinv"))
        for w in (0xBA000400, 0xBA1F87EF):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "fallback", "rmif"))
        # RMIF with bit 4 set is UNALLOCATED -> unchanged
        self.assertEqual(MOD.decode_and_rewrite_word(0xBA000410), (0xBA000410, "unchanged", ""))
        self.assertEqual(MOD.decode_and_rewrite_word(0x3A00080D | (5 << 5)), (0x3A00080D | (5 << 5), "fallback", "setf8"))
        self.assertEqual(MOD.decode_and_rewrite_word(0x3A00480D | (30 << 5)), (0x3A00480D | (30 << 5), "fallback", "setf16"))

        # FEAT_FCMA: FCADD & FCMLA (vector + indexed) -> fallback (untouched)
        for w in (0x2E40E400, 0x6E40E400, 0x2E80E400, 0x6E80E400, 0x6EC0E400, 0x6EC0F400):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "fallback", "fcadd"))
        for w in (0x2E40C400, 0x6E40C400, 0x2E80C400, 0x6E80C400, 0x6EC0C400, 0x6EC0DC00):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "fallback", "fcmla"))
        for w in (0x2F401000, 0x6F403000, 0x6F805000, 0x6F807000):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "fallback", "fcmla_elem"))
        # Invalid FCMA size=00 or Q=0,size=11 must NOT match
        for w in (0x2E00E400, 0x2EC0E400, 0x2E00C400, 0x2EC0C400, 0x2F801000):
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "unchanged", ""))

        # MRS/MSR register forms for DIT/SSBS -> rewritten (MOV Xt, XZR / NOP, Rt==31 -> NOP)
        self.assertEqual(MOD.decode_and_rewrite_word(0xD53B42A0), (0xAA1F03E0, "rewritten", "mrs_dit"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD53B42BF), (MOD.ARM64_NOP, "rewritten", "mrs_dit"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD51B42A1), (MOD.ARM64_NOP, "rewritten", "msr_dit_reg"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD53B42C2), (0xAA1F03E2, "rewritten", "mrs_ssbs"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD53B42DF), (MOD.ARM64_NOP, "rewritten", "mrs_ssbs"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD51B42C3), (MOD.ARM64_NOP, "rewritten", "msr_ssbs_reg"))

    def test_strict_fallbacks_and_hint_nops_and_non_pac(self):
        # ERETAA/ERETAB -> ERET (0xD69F03E0)
        self.assertEqual(MOD.decode_and_rewrite_word(0xD69F0BFF), (MOD.ARM64_ERET, "rewritten", "eretaa"))
        self.assertEqual(MOD.decode_and_rewrite_word(0xD69F0FFF), (MOD.ARM64_ERET, "rewritten", "eretab"))

        # PACGA Xd, Xn, Xm -> EOR Xd, Xn, Xm (Rm != 31) / MOV Xd, Xn (Rm == 31) / NOP (Rd == 31)
        # Real Mi Pad 6 crash word: 0x9AC13231 = pacga x17, x17, x1 -> 0xCA010231 = eor x17, x17, x1
        self.assertEqual(MOD.decode_and_rewrite_word(0x9AC13231), (0xCA010231, "rewritten", "pacga"))
        pacga_sp = 0x9AC03000 | (31 << 16) | (17 << 5) | 17  # pacga x17, x17, sp -> mov x17, x17
        self.assertEqual(MOD.decode_and_rewrite_word(pacga_sp), (0xAA1103F1, "rewritten", "pacga"))
        pacga_xzr = 0x9AC03000 | (2 << 16) | (1 << 5) | 31   # pacga xzr, x1, x2 -> nop
        self.assertEqual(MOD.decode_and_rewrite_word(pacga_xzr), (MOD.ARM64_NOP, "rewritten", "pacga"))

        # FJCVTZS remains strictly untouched fallback
        fjcvtzs = 0x1E7E0000 | (3 << 5) | 4  # fjcvtzs w4, d3
        self.assertEqual(MOD.decode_and_rewrite_word(fjcvtzs), (fjcvtzs, "fallback", "fjcvtzs"))

        # All 13 HINT-space PAC opcodes remain untouched as native NOPs
        for w, name in MOD.HINT_PAC_OPCODES.items():
            self.assertEqual(MOD.decode_and_rewrite_word(w), (w, "hint_nop_native", name))

        # Common non-PAC ARM64 instructions must NEVER false-match
        non_pac = [
            0xD503201F,  # NOP
            0xD65F03C0,  # RET
            0xD69F03E0,  # ERET
            0xD61F0200,  # BR X16
            0xD63F0200,  # BLR X16
            0xF9400000,  # LDR X0, [X0]
            0xF8400C00,  # LDR X0, [X0, #0]!
            0xF8616800,  # LDR X0, [X0, X1] (register offset, bit 11=1, bit 10=0)
            0xF8210000,  # LDADDAL / STADD (atomic, bit 10=0)
            0x9AC12020,  # LSLV X0, X1, X1 (DP2, opcode=001000 != 001100)
            0xDAC00000,  # RBIT X0, X0 (DP1, opcode2=00000 != 00001)
            0xAA0003E1,  # MOV X1, X0
            0x94000001,  # BL +4
        ]
        for w in non_pac:
            nw, st, mn = MOD.decode_and_rewrite_word(w)
            self.assertEqual((nw, st, mn), (w, "unchanged", ""), f"False positive on {w:#x}")


class TestMachOContainerRewriting(unittest.TestCase):
    def test_thin_arm64e_data_in_code_and_ldr_literal_protection(self):
        # Build __TEXT,__text with:
        #   [0]  paciasp (HINT native)
        #   [1]  autda x16, x17 -> NOP
        #   [2]  xpacd x17 -> NOP
        #   [3]  ldr x2, +16 (points to [7..8] literal pool containing RETAB + PACIA bit patterns!)
        #   [4]  blraa x16, x17 -> BLR X16
        #   [5]  ldraa x8, [x9, #24] -> LDR X8, [X9, #24]
        #   [6]  retaa -> RET
        #   [7]  0xD65F0FFF (literal data matching RETAB — protected by LDR literal!)
        #   [8]  0xDAC10000 (literal data matching PACIA — protected by LDR literal!)
        #   [9]  0xD65F0BFF (data-in-code matching RETAA — protected by LC_DATA_IN_CODE!)
        #   [10] 0xDAC147F1 (data-in-code matching XPACD — protected by LC_DATA_IN_CODE!)
        #   [11] ldraa x1, [x2, #-512] (out-of-range fallback!)
        #   [12] eretaa (fallback!)
        #   [13] pacga x0, x1, x2 (fallback!)
        #   [14] fjcvtzs w0, d1 (fallback!)
        words = [
            0xD503233F,                   # [0] paciasp
            0xDAC11A30,                   # [1] autda x16, x17
            0xDAC147F1,                   # [2] xpacd x17
            enc_ldr_literal_x(16, 2),     # [3] ldr x2, pc+16 -> [7..8] (8 bytes)
            0xD73F0800 | (16 << 5) | 17,  # [4] blraa x16, x17
            enc_ldraa(0, 24, 0, 9, 8),    # [5] ldraa x8, [x9, #24]
            0xD65F0BFF,                   # [6] retaa
            0xD65F0FFF,                   # [7] literal pool word 0 (looks like RETAB!)
            0xDAC10000,                   # [8] literal pool word 1 (looks like PACIA!)
            0xD65F0BFF,                   # [9] LC_DATA_IN_CODE word 0 (looks like RETAA!)
            0xDAC147F1,                   # [10] LC_DATA_IN_CODE word 1 (looks like XPACD!)
            enc_ldraa(0, -512, 0, 2, 1),  # [11] ldraa OOB
            0xD69F0BFF,                   # [12] eretaa
            0x9AC23020,                   # [13] pacga x0, x1, x2
            0x1E7E0020,                   # [14] fjcvtzs w0, d1
        ]
        # LC_DATA_IN_CODE covers words [9..10] (byte offset 36, length 8)
        macho_bytes, sec_offs = build_macho64(
            [("__TEXT", "__text", pack_words(words), MOD.S_ATTR_PURE_INSTRUCTIONS)],
            data_in_code_rel_to_sec0=[(9 * 4, 8, 1)],
            include_code_sig=True,
        )

        # Dry-run must not mutate bytes
        dry_out, dry_rep = MOD.rewrite_macho_bytes(macho_bytes, dry_run=True)
        self.assertEqual(dry_out, macho_bytes)
        self.assertEqual(dry_rep["rewritten_total"], 7)  # autda, xpacd, blraa, ldraa, retaa, eretaa, pacga
        self.assertEqual(dry_rep["fallback_total"], 2)   # ldraa OOB, fjcvtzs
        self.assertEqual(dry_rep["hint_nop_native_total"], 1)
        self.assertEqual(dry_rep["words_excluded"], 4)  # 2 LDR literal + 2 LC_DATA_IN_CODE
        self.assertTrue(dry_rep["has_code_signature"])

        # Real rewrite with --verify
        out_bytes, rep = MOD.rewrite_macho_bytes(macho_bytes, verify=True)
        self.assertTrue(rep["verified"])
        self.assertEqual(rep["rewritten_total"], 7)
        self.assertEqual(rep["fallback_total"], 2)

        out_words = list(struct.unpack_from(f"<{len(words)}I", out_bytes, sec_offs[0]))
        self.assertEqual(out_words[0], 0xD503233F)                    # paciasp unchanged
        self.assertEqual(out_words[1], MOD.ARM64_NOP)                 # autda -> NOP
        self.assertEqual(out_words[2], MOD.ARM64_NOP)                 # xpacd -> NOP
        self.assertEqual(out_words[4], MOD.ARM64_BLR_BASE | (16 << 5))# blraa -> BLR X16
        self.assertEqual(out_words[5], enc_ldr_uoff(24, 9, 8))        # ldraa -> LDR
        self.assertEqual(out_words[6], MOD.ARM64_RET)                 # retaa -> RET
        # Protected literal pool & LC_DATA_IN_CODE words MUST be untouched!
        self.assertEqual(out_words[7], 0xD65F0FFF)
        self.assertEqual(out_words[8], 0xDAC10000)
        self.assertEqual(out_words[9], 0xD65F0BFF)
        self.assertEqual(out_words[10], 0xDAC147F1)
        # Rewritten eretaa & pacga; fallbacks ldraa OOB & fjcvtzs untouched
        self.assertEqual(out_words[11], words[11])                    # ldraa OOB untouched
        self.assertEqual(out_words[12], MOD.ARM64_ERET)               # eretaa -> ERET
        self.assertEqual(out_words[13], 0xCA020020)                   # pacga x0, x1, x2 -> eor x0, x1, x2
        self.assertEqual(out_words[14], words[14])                    # fjcvtzs untouched

        # Idempotency: second pass rewrites 0 instructions and produces byte-identical output
        out2, rep2 = MOD.rewrite_macho_bytes(out_bytes, verify=True)
        self.assertEqual(out2, out_bytes)
        self.assertEqual(rep2["rewritten_total"], 0)
        self.assertEqual(rep2["fallback_total"], 2)

    def test_known_sha256_k_literal_pool_excluded(self):
        # Standard SHA-256 K table (64 LE uint32 words) matching emit_prelink.py SHA256_K_DIGEST
        sha256_k = [
            0x428A2F98, 0x71374491, 0xB5C0FBCF, 0xE9B5DBA5, 0x3956C25B, 0x59F111F1, 0x923F82A4, 0xAB1C5ED5,
            0xD807AA98, 0x12835B01, 0x243185BE, 0x550C7DC3, 0x72BE5D74, 0x80DEB1FE, 0x9BDC06A7, 0xC19BF174,
            0xE49B69C1, 0xEFBE4786, 0x0FC19DC6, 0x240CA1CC, 0x2DE92C6F, 0x4A7484AA, 0x5CB0A9DC, 0x76F988DA,
            0x983E5152, 0xA831C66D, 0xB00327C8, 0xBF597FC7, 0xC6E00BF3, 0xD5A79147, 0x06CA6351, 0x14292967,
            0x27B70A85, 0x2E1B2138, 0x4D2C6DFC, 0x53380D13, 0x650A7354, 0x766A0ABB, 0x81C2C92E, 0x92722C85,
            0xA2BFE8A1, 0xA81A664B, 0xC24B8B70, 0xC76C51A3, 0xD192E819, 0xD6990624, 0xF40E3585, 0x106AA070,
            0x19A4C116, 0x1E376C08, 0x2748774C, 0x34B0BCB5, 0x391C0CB3, 0x4ED8AA4A, 0x5B9CCA4F, 0x682E6FF3,
            0x748F82EE, 0x78A5636F, 0x84C87814, 0x8CC70208, 0x90BEFFFA, 0xA4506CEB, 0xBEF9A3F7, 0xC67178F2,
        ]
        k_bytes = pack_words(sha256_k)
        self.assertEqual(hashlib.sha256(k_bytes).hexdigest(), MOD.SHA256_K_DIGEST)

        payload = pack_words([0xD65F0BFF]) + k_bytes + pack_words([0xD65F0FFF])
        macho_bytes, sec_offs = build_macho64(
            [("__TEXT_EXEC", "__text", payload, MOD.S_ATTR_PURE_INSTRUCTIONS)],
        )
        out_bytes, rep = MOD.rewrite_macho_bytes(macho_bytes, verify=True)
        self.assertEqual(rep["rewritten_total"], 2)
        self.assertEqual(len(rep["known_literal_pools"]), 1)
        self.assertEqual(rep["known_literal_pools"][0]["label"], "sha256_k")
        self.assertEqual(rep["words_excluded"], 64)
        # Verify the SHA-256 table bytes remained intact
        off = sec_offs[0]
        self.assertEqual(out_bytes[off + 4 : off + 4 + 256], k_bytes)

    def test_universal_fat_preserves_non_arm64e_slice(self):
        arm64e_slice, _ = build_macho64(
            [("__TEXT", "__text", pack_words([0xDAC10000, 0xD65F0BFF]), MOD.S_ATTR_PURE_INSTRUCTIONS)],
            cpusubtype=MOD.CPU_SUBTYPE_ARM64E,
        )
        arm64_slice, _ = build_macho64(
            [("__TEXT", "__text", pack_words([0xDAC10000, 0xD65F0BFF]), MOD.S_ATTR_PURE_INSTRUCTIONS)],
            cpusubtype=MOD.CPU_SUBTYPE_ARM64_ALL,
        )
        fat = build_fat32([
            (MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64_ALL, arm64_slice),
            (MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64E, arm64e_slice),
        ])

        # Default mode: ONLY arm64e slice is rewritten; plain arm64 slice is untouched
        out_default, rep_default = MOD.rewrite_macho_bytes(fat, verify=True)
        self.assertEqual(rep_default["container"], "fat32")
        self.assertEqual(rep_default["slices_total"], 2)
        self.assertEqual(rep_default["slices_eligible"], 1)
        self.assertEqual(rep_default["rewritten_total"], 2)
        self.assertIn(arm64_slice, out_default)

        # --allow-arm64 mode: BOTH slices are rewritten
        out_both, rep_both = MOD.rewrite_macho_bytes(fat, allow_arm64=True, verify=True)
        self.assertEqual(rep_both["slices_eligible"], 2)
        self.assertEqual(rep_both["rewritten_total"], 4)
        self.assertNotEqual(out_both, out_default)

    def test_fileset_kext_text_exec_and_data_in_code(self):
        words = [
            0xDAC11010,                  # autia x16, x0 -> NOP
            0xD61F081F | (16 << 5),      # braaz x16 -> BR X16
            0xD65F0BFF,                  # retaa (protected by child LC_DATA_IN_CODE!)
            enc_ldraa(1, -16, 1, 31, 1), # ldrab x1, [sp, #-16]! -> LDR X1, [SP, #-16]!
        ]
        fs_bytes, code_off = build_fileset(pack_words(words), child_dic_rel=[(8, 4, 1)])
        out_bytes, rep = MOD.rewrite_macho_bytes(fs_bytes, verify=True)
        self.assertTrue(rep["verified"])
        self.assertEqual(rep["rewritten_total"], 3)
        self.assertEqual(rep["words_excluded"], 1)
        out_words = list(struct.unpack_from("<4I", out_bytes, code_off))
        self.assertEqual(out_words[0], MOD.ARM64_NOP)
        self.assertEqual(out_words[1], MOD.ARM64_BR_BASE | (16 << 5))
        self.assertEqual(out_words[2], 0xD65F0BFF)  # protected by LC_DATA_IN_CODE
        self.assertEqual(out_words[3], enc_ldr_pre(-16, 31, 1))

    def test_ro_prelink_text_kats_never_corrupted(self):
        # Regression test for real macOS 27.3 corecrypto PBKDF_SHA2 KAT (-75) bug:
        # MH_FILESET outer __PRELINK_TEXT,__text has maxprot=initprot=1 (RO) even though its section
        # flags carry 0x80000400 (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS).
        # The exact Mi Pad 6 PBKDF_SHA2 KAT word 0xF8B346B0 (matches LDRAB) MUST NEVER be modified!
        ro_kat_words = [0xF8B346B0, 0xF8ABC6F8, 0xF83A9497, 0xD65F0BFF]
        exec_words = [0xD65F0FFF, 0x9AC13231]
        # Build Mach-O with 2 segments:
        #   seg 0: __PRELINK_TEXT (maxprot=1, initprot=1 -> RO!) with __text flags=0x80000400
        #   seg 1: __TEXT_EXEC (maxprot=5, initprot=5 -> RX!) with __text flags=0x80000400
        ro_payload = pack_words(ro_kat_words)
        rx_payload = pack_words(exec_words)
        buf = bytearray(0x300)
        struct.pack_into("<8I", buf, 0, MOD.MH_MAGIC_64, MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64E, 0xC, 2, 304, 0, 0)
        # Segment 0: RO __PRELINK_TEXT @ 0x200
        struct.pack_into(
            "<II16sQQQQIIII", buf, 32,
            MOD.LC_SEGMENT_64, 152, b"__PRELINK_TEXT".ljust(16, b"\x00"),
            0xFFFFFE000700C000, len(ro_payload), 0x200, len(ro_payload), 1, 1, 1, 0,
        )
        struct.pack_into(
            "<16s16sQQIIIIIIII", buf, 32 + 72,
            b"__text".ljust(16, b"\x00"), b"__PRELINK_TEXT".ljust(16, b"\x00"),
            0xFFFFFE000700C000, len(ro_payload), 0x200, 4, 0, 0, 0x80000400, 0, 0, 0,
        )
        # Segment 1: RX __TEXT_EXEC @ 0x280
        struct.pack_into(
            "<II16sQQQQIIII", buf, 32 + 152,
            MOD.LC_SEGMENT_64, 152, b"__TEXT_EXEC".ljust(16, b"\x00"),
            0xFFFFFE0008B40000, len(rx_payload), 0x280, len(rx_payload), 5, 5, 1, 0,
        )
        struct.pack_into(
            "<16s16sQQIIIIIIII", buf, 32 + 152 + 72,
            b"__text".ljust(16, b"\x00"), b"__TEXT_EXEC".ljust(16, b"\x00"),
            0xFFFFFE0008B40000, len(rx_payload), 0x280, 4, 0, 0, 0x80000400, 0, 0, 0,
        )
        buf[0x200 : 0x200 + len(ro_payload)] = ro_payload
        buf[0x280 : 0x280 + len(rx_payload)] = rx_payload

        out_bytes, rep = MOD.rewrite_macho_bytes(bytes(buf), verify=True)
        self.assertTrue(rep["verified"])
        self.assertEqual(rep["sections_scanned"], 1)
        self.assertEqual(rep["rewritten_total"], 2)
        # RO __PRELINK_TEXT KAT bytes MUST be 100% untouched!
        self.assertEqual(out_bytes[0x200 : 0x200 + len(ro_payload)], ro_payload)
        # RX __TEXT_EXEC PAC instructions MUST be rewritten!
        self.assertEqual(list(struct.unpack_from("<2I", out_bytes, 0x280)), [MOD.ARM64_RET, 0xCA010231])

    def test_cli_dry_run_stats_verify_and_json(self):
        words = [
            0xD503233F,                   # paciasp (hint)
            0xDAC123E0 | 16,              # paciza x16 -> NOP
            0xD65F0FFF,                   # retab -> RET
            enc_ldraa(0, -4096, 0, 1, 2), # ldraa OOB (fallback)
        ]
        macho_bytes, _ = build_macho64(
            [("__TEXT", "__text", pack_words(words), MOD.S_ATTR_PURE_INSTRUCTIONS)],
        )
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "sample_arm64e.macho"
            dst = Path(td) / "sample_rewritten.macho"
            src.write_bytes(macho_bytes)

            # 1. --dry-run --stats --json
            p1 = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(src), "--dry-run", "--stats", "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            j1 = json.loads(p1.stdout)
            self.assertTrue(j1["dry_run"])
            self.assertEqual(j1["rewritten_total"], 2)
            self.assertEqual(j1["fallback_total"], 1)
            self.assertEqual(j1["hint_nop_native_total"], 1)
            self.assertEqual(src.read_bytes(), macho_bytes)

            # 2. -o dst --stats --verify
            p2 = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(src), "-o", str(dst), "--stats", "--verify"],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("VERIFIED:", p2.stdout)
            self.assertIn("paciza=1", p2.stdout)
            self.assertIn("retab=1", p2.stdout)
            self.assertIn("ldraa_oob=1", p2.stdout)

            # 3. Second pass on dst --in-place --verify is idempotent (0 rewrites)
            p3 = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(dst), "--in-place", "--verify", "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            j3 = json.loads(p3.stdout)
            self.assertTrue(j3["verified"])
            self.assertEqual(j3["rewritten_total"], 0)
            self.assertEqual(j3["fallback_total"], 1)

            # 4. Read-only --verify succeeds on rewritten dst and fails on unrewritten src
            p4 = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(dst), "--verify", "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertTrue(json.loads(p4.stdout)["verified"])
            p5 = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(src), "--verify"],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p5.returncode, 0)

    def test_refuses_write_inside_readonly_woa(self):
        with self.assertRaises(PermissionError):
            MOD._assert_not_readonly_woa(Path("/run/media/eslam/linux/woa/should_never_write.bin"))

    def test_dyld_shared_cache_arm64e_slice(self):
        # Synthetic minimal dyld_v1 arm64e shared cache with 1 mapping and 1 embedded Mach-O image
        # Layout:
        #   0x000..0x040: dyld_cache_header
        #   0x040..0x060: 1 mapping (vmaddr=0x180000000, size=0x400, fileOffset=0)
        #   0x060..0x080: 1 image info (address=0x180000100, pathFileOffset=0x080)
        #   0x080..0x0a0: "/usr/lib/libtest.dylib\0"
        #   0x100..0x240: embedded Mach-O 64 header + LC_SEGMENT_64(__TEXT, __text @ cache_off=0x280)
        #   0x280..0x290: 4 instructions: pacibsp, autib x30, sp, ldraa x0, [x1, #8], retab
        words = [0xD503237F, 0xDAC117FE, enc_ldraa(0, 8, 0, 1, 0), 0xD65F0FFF]
        buf = bytearray(0x400)
        buf[:16] = b"dyld_v1  arm64e\x00"
        struct.pack_into("<IIII", buf, 16, 0x40, 1, 0x60, 1)
        struct.pack_into("<QQQII", buf, 0x40, 0x180000000, 0x400, 0, 5, 5)
        struct.pack_into("<QQQII", buf, 0x60, 0x180000100, 0, 0, 0x80, 0)
        path_bytes = b"/usr/lib/libtest.dylib\x00"
        buf[0x80 : 0x80 + len(path_bytes)] = path_bytes

        struct.pack_into("<8I", buf, 0x100, MOD.MH_MAGIC_64, MOD.CPU_TYPE_ARM64, MOD.CPU_SUBTYPE_ARM64E, 6, 1, 152, 0, 0)
        struct.pack_into(
            "<II16sQQQQIIII", buf, 0x120,
            MOD.LC_SEGMENT_64, 152, b"__TEXT".ljust(16, b"\x00"),
            0x180000280, 16, 0x280, 16, 5, 5, 1, 0,
        )
        struct.pack_into(
            "<16s16sQQIIIIIIII", buf, 0x120 + 72,
            b"__text".ljust(16, b"\x00"), b"__TEXT".ljust(16, b"\x00"),
            0x180000280, 16, 0x280, 4, 0, 0, MOD.S_ATTR_PURE_INSTRUCTIONS, 0, 0, 0,
        )
        buf[0x280 : 0x290] = pack_words(words)

        out_bytes, rep = MOD.rewrite_macho_bytes(bytes(buf), verify=True)
        self.assertEqual(rep["container"], "dyld_shared_cache")
        self.assertTrue(rep["verified"])
        self.assertEqual(rep["rewritten_total"], 3)
        self.assertEqual(rep["hint_nop_native_total"], 1)
        out_words = list(struct.unpack_from("<4I", out_bytes, 0x280))
        self.assertEqual(out_words, [0xD503237F, MOD.ARM64_NOP, enc_ldr_uoff(8, 1, 0), MOD.ARM64_RET])

    def test_dyld_split_subcache_and_symbols_subcache(self):
        # 1. Split executable subcache (.01): imagesCount=0, 1 RX mapping with raw ARM64e code
        code_words = [
            0xD65F0BFF,  # retaa -> RET
            0xF8BFC020,  # ldapr x0, [x1] -> LDAR x0, [x1]
            0xD503415F,  # msr dit, #1 -> NOP
            0x6E80C400,  # fcmla v0.4s -> fallback
        ]
        sub01 = bytearray(0x200)
        sub01[:16] = b"dyld_v1  arm64e\x00"
        struct.pack_into("<IIII", sub01, 16, 0x40, 1, 0, 0)
        struct.pack_into("<QQQII", sub01, 0x40, 0x190000000, 0x100, 0x100, 5, 5)  # RX mapping @ 0x100
        sub01[0x100 : 0x110] = pack_words(code_words)

        out01, rep01 = MOD.rewrite_macho_bytes(bytes(sub01), verify=True)
        self.assertEqual(rep01["container"], "dyld_shared_subcache")
        self.assertTrue(rep01["verified"])
        self.assertEqual(rep01["rewritten_total"], 3)
        self.assertEqual(rep01["rewritten_pac_total"], 1)
        self.assertEqual(rep01["rewritten_ldapr_total"], 1)
        self.assertEqual(rep01["rewritten_pstate_total"], 1)
        self.assertEqual(rep01["fallback_total"], 1)
        self.assertEqual(
            list(struct.unpack_from("<4I", out01, 0x100)),
            [MOD.ARM64_RET, 0xC8DFFC20, MOD.ARM64_NOP, 0x6E80C400],
        )

        # 2. Split .symbols subcache: non-executable mapping only -> 0 rewrites, bytes untouched!
        sym = bytearray(0x200)
        sym[:16] = b"dyld_v1  arm64e\x00"
        struct.pack_into("<IIII", sym, 16, 0x40, 1, 0, 0)
        struct.pack_into("<QQQII", sym, 0x40, 0x1A0000000, 0x100, 0x100, 1, 1)  # RO mapping only
        sym[0x100 : 0x110] = pack_words(code_words)
        out_sym, rep_sym = MOD.rewrite_macho_bytes(bytes(sym), verify=True)
        self.assertEqual(rep_sym["container"], "dyld_shared_subcache_symbols")
        self.assertEqual(rep_sym["rewritten_total"], 0)
        self.assertEqual(out_sym, bytes(sym))


if __name__ == "__main__":
    unittest.main(verbosity=2)
