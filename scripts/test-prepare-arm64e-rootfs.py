#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit & CLI tests for One-Command Tier 1 Rootfs Pipeline (`scripts/prepare-arm64e-rootfs.py`)."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT_DIR = Path(__file__).resolve().parent
PIPELINE_PATH = SCRIPT_DIR / "prepare-arm64e-rootfs.py"
TEST_REWRITER_PATH = SCRIPT_DIR / "test-rewrite-arm64e-pac.py"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PIPE = _load("prepare_arm64e_rootfs", PIPELINE_PATH)
TREW = _load("test_rewrite_arm64e_pac", TEST_REWRITER_PATH)
REW = PIPE.REWRITER


def _build_primary_dsc(words: list[int]) -> bytes:
    buf = bytearray(0x400)
    buf[:16] = b"dyld_v1  arm64e\x00"
    struct.pack_into("<IIII", buf, 16, 0x40, 1, 0x60, 1)
    struct.pack_into("<QQQII", buf, 0x40, 0x180000000, 0x400, 0, 5, 5)
    struct.pack_into("<QQQII", buf, 0x60, 0x180000100, 0, 0, 0x80, 0)
    pbytes = b"/usr/lib/libSystem.B.dylib\x00"
    buf[0x80 : 0x80 + len(pbytes)] = pbytes
    struct.pack_into("<8I", buf, 0x100, REW.MH_MAGIC_64, REW.CPU_TYPE_ARM64, REW.CPU_SUBTYPE_ARM64E, 6, 1, 152, 0, 0)
    struct.pack_into(
        "<II16sQQQQIIII", buf, 0x120,
        REW.LC_SEGMENT_64, 152, b"__TEXT".ljust(16, b"\x00"),
        0x180000280, len(words) * 4, 0x280, len(words) * 4, 5, 5, 1, 0,
    )
    struct.pack_into(
        "<16s16sQQIIIIIIII", buf, 0x120 + 72,
        b"__text".ljust(16, b"\x00"), b"__TEXT".ljust(16, b"\x00"),
        0x180000280, len(words) * 4, 0x280, 4, 0, 0, REW.S_ATTR_PURE_INSTRUCTIONS, 0, 0, 0,
    )
    buf[0x280 : 0x280 + len(words) * 4] = TREW.pack_words(words)
    return bytes(buf)


def _build_subcache(words: list[int], executable: bool) -> bytes:
    buf = bytearray(0x200)
    buf[:16] = b"dyld_v1  arm64e\x00"
    struct.pack_into("<IIII", buf, 16, 0x40, 1, 0, 0)
    prot = 5 if executable else 1
    struct.pack_into("<QQQII", buf, 0x40, 0x190000000, 0x100, 0x100, prot, prot)
    buf[0x100 : 0x100 + len(words) * 4] = TREW.pack_words(words)
    return bytes(buf)


class TestPrepareArm64eRootfs(unittest.TestCase):
    def _populate_staging_rootfs(self, root: Path) -> None:
        (root / "usr/bin").mkdir(parents=True)
        (root / "System/Library/Caches/com.apple.dyld").mkdir(parents=True)
        (root / "System/Library/KernelCollections").mkdir(parents=True)
        (root / "etc").mkdir(parents=True)

        # 1. Signed thin ARM64e Mach-O binary (PAC + LDAPR + MSR DIT + FlagM fallback)
        thin_words = [
            0xD503233F,  # paciasp (hint)
            0xDAC11A30,  # autda x16, x17 -> NOP
            0xF8BFC020,  # ldapr x0, [x1] -> LDAR x0, [x1]
            0xD503415F,  # msr dit, #1 -> NOP
            0xD500401F,  # cfinv (fallback)
            0xD65F0BFF,  # retaa -> RET
        ]
        thin_bytes, _ = TREW.build_macho64(
            [("__TEXT", "__text", TREW.pack_words(thin_words), REW.S_ATTR_PURE_INSTRUCTIONS)],
            include_code_sig=True,
        )
        (root / "usr/bin/demo_tool").write_bytes(thin_bytes)

        # 2. Universal FAT32 binary (arm64 + arm64e)
        arm64e_sl, _ = TREW.build_macho64(
            [("__TEXT", "__text", TREW.pack_words([0x38BFC3E0, 0xD65F0FFF]), REW.S_ATTR_PURE_INSTRUCTIONS)],
            cpusubtype=REW.CPU_SUBTYPE_ARM64E,
            include_code_sig=True,
        )
        arm64_sl, _ = TREW.build_macho64(
            [("__TEXT", "__text", TREW.pack_words([0xD65F03C0]), REW.S_ATTR_PURE_INSTRUCTIONS)],
            cpusubtype=REW.CPU_SUBTYPE_ARM64_ALL,
        )
        (root / "usr/bin/universal_tool").write_bytes(
            TREW.build_fat32([
                (REW.CPU_TYPE_ARM64, REW.CPU_SUBTYPE_ARM64_ALL, arm64_sl),
                (REW.CPU_TYPE_ARM64, REW.CPU_SUBTYPE_ARM64E, arm64e_sl),
            ])
        )

        # 3. MH_FILESET kernelcache with __TEXT_EXEC (pacia, msr ssbs #1, eretaa -> ERET, fjcvtzs -> fallback)
        fs_bytes, _ = TREW.build_fileset(
            TREW.pack_words([0xDAC10000, 0xD503413F, 0xD69F0BFF, 0x1E7E0020])
        )
        (root / "System/Library/KernelCollections/BootKernelExtensions.kc").write_bytes(fs_bytes)

        # 4. Primary dyld_shared_cache_arm64e + split .01 executable subcache + .symbols subcache
        dsc_dir = root / "System/Library/Caches/com.apple.dyld"
        (dsc_dir / "dyld_shared_cache_arm64e").write_bytes(
            _build_primary_dsc([0xDAC147F1, 0xB8BFC000, 0xD65F0BFF])  # xpacd, ldapr32, retaa
        )
        (dsc_dir / "dyld_shared_cache_arm64e.01").write_bytes(
            _build_subcache([0x78BFC020, 0x6E80E400], executable=True)  # ldaprh + fcadd fallback
        )
        (dsc_dir / "dyld_shared_cache_arm64e.symbols").write_bytes(
            _build_subcache([0xD65F0BFF, 0xDAC10000], executable=False)  # non-exec symbols untouched
        )

        # 5. Non-Mach-O file and symlink (must be ignored safely!)
        (root / "etc/hosts").write_text("127.0.0.1 localhost\n")
        (root / "usr/bin/demo_link").symlink_to("demo_tool")

    def test_dry_run_output_dir_parallel_verify_and_manifest(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            rootfs = td_path / "rootfs"
            out_dir = td_path / "out_rootfs"
            manifest_file = td_path / "manifest.json"
            self._populate_staging_rootfs(rootfs)

            # 1. Default dry-run: discovers all 6 Mach-O/DSC files, modifies nothing
            m_dry = PIPE.prepare_rootfs(rootfs, dry_run=True, jobs=4)
            t = m_dry["totals"]
            self.assertEqual(t["files_discovered"], 6)
            self.assertEqual(t["files_ok"], 6)
            self.assertEqual(t["files_error"], 0)
            self.assertEqual(t["files_modified"], 0)
            self.assertEqual(t["files_would_modify"], 5)  # .symbols has 0 rewrites
            self.assertEqual(t["rewritten_pac_total"], 7)      # autda, retaa, retab, pacia, eretaa, xpacd, retaa
            self.assertEqual(t["rewritten_ldapr_total"], 4)    # ldapr64, ldaprb, ldapr32, ldaprh
            self.assertEqual(t["rewritten_pstate_total"], 2)   # msr dit #1, msr ssbs #1
            self.assertEqual(t["rewritten_total"], 13)
            self.assertEqual(t["fallback_total"], 3)           # cfinv, fjcvtzs, fcadd
            self.assertEqual(t["hint_nop_native_total"], 1)    # paciasp

            # 2. Rewrite to --output-dir with --verify -j 4 + --manifest
            p = subprocess.run(
                [
                    sys.executable,
                    str(PIPELINE_PATH),
                    str(rootfs),
                    "--output-dir",
                    str(out_dir),
                    "--verify",
                    "--stats",
                    "-j",
                    "4",
                    "--manifest",
                    str(manifest_file),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("VERIFIED:", p.stdout)
            self.assertIn("pac=7, ldapr=4, pstate=2", p.stdout)

            manifest = json.loads(manifest_file.read_text())
            self.assertEqual(manifest["totals"]["files_modified"], 5)
            self.assertEqual(manifest["totals"]["rewritten_total"], 13)
            rr = manifest["resign_recipe"]
            self.assertEqual(rr["modified_signed_macho_count"], 2)
            self.assertEqual(rr["modified_shared_cache_count"], 2)
            self.assertEqual(len(rr["macos_codesign_commands"]), 2)
            self.assertEqual(len(rr["linux_ldid_commands"]), 2)

            # 3. Verify output_dir is idempotent: read-only --verify on out_dir passes with 0 rewrites!
            p_check = subprocess.run(
                [sys.executable, str(PIPELINE_PATH), str(out_dir), "--verify", "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            m_check = json.loads(p_check.stdout)
            self.assertEqual(m_check["totals"]["files_error"], 0)
            self.assertEqual(m_check["totals"]["rewritten_total"], 0)
            self.assertEqual(m_check["totals"]["fallback_total"], 3)

            # 4. Verify .symbols was preserved byte-for-byte
            self.assertEqual(
                (out_dir / "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.symbols").read_bytes(),
                (rootfs / "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.symbols").read_bytes(),
            )

    def test_in_place_and_symlink_preserved(self):
        with tempfile.TemporaryDirectory() as td:
            rootfs = Path(td) / "rootfs_ip"
            self._populate_staging_rootfs(rootfs)
            before_sha = PIPE.prepare_rootfs(rootfs, dry_run=True)["files"][0]["input_sha256"]

            m = PIPE.prepare_rootfs(rootfs, in_place=True, verify=True, jobs=2)
            self.assertEqual(m["totals"]["files_error"], 0)
            self.assertEqual(m["totals"]["files_modified"], 5)
            self.assertEqual(m["totals"]["rewritten_total"], 13)
            # Symlink and non-Mach-O file remain untouched
            self.assertTrue((rootfs / "usr/bin/demo_link").is_symlink())
            self.assertEqual((rootfs / "etc/hosts").read_text(), "127.0.0.1 localhost\n")
            # Re-running in-place with verify is completely idempotent (0 rewrites)
            m2 = PIPE.prepare_rootfs(rootfs, dry_run=True, verify=True, jobs=2)
            self.assertEqual(m2["totals"]["files_error"], 0)
            self.assertEqual(m2["totals"]["rewritten_total"], 0)
            self.assertNotEqual(m2["files"][0]["input_sha256"], before_sha)

    def test_refuses_writing_inside_readonly_woa(self):
        with self.assertRaises(PermissionError):
            PIPE.assert_not_readonly_woa(Path("/run/media/eslam/linux/woa/never_write"))
        with tempfile.TemporaryDirectory() as td:
            rootfs = Path(td)
            self._populate_staging_rootfs(rootfs)
            p = subprocess.run(
                [
                    sys.executable,
                    str(PIPELINE_PATH),
                    str(rootfs),
                    "--output-dir",
                    "/run/media/eslam/linux/woa/bad_out",
                ],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("FAIL:", p.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
