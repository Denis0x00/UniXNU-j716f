# SPDX-License-Identifier: BSD-2-Clause-Patent
import importlib.util
import tempfile
import unittest
from pathlib import Path


def _load_module():
    script_path = Path(__file__).resolve().parents[1] / "extract-j716f-primelist.py"
    spec = importlib.util.spec_from_file_location("extract_j716f_primelist", script_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_module()


class ExtractPrimeListTests(unittest.TestCase):
    def test_scan_os_and_cryptex_roots(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "os"
            cryptex = Path(td) / "cryptex"
            (root / "System/Library/Frameworks/CoreImage.framework").mkdir(parents=True)
            (root / "System/Library/Frameworks/CoreImage.framework/default.metallib").write_bytes(b"MTLB")
            (root / "System/Library/Frameworks/CoreImage.framework/CoreImage").write_bytes(b"bin")
            (root / "Applications/SpringBoard.app").mkdir(parents=True)
            (root / "Applications/SpringBoard.app/shaders.metallib").write_bytes(b"MTLB")
            (root / "usr/lib").mkdir(parents=True)
            (root / "usr/lib/ignored.metallib").write_bytes(b"MTLB")

            (cryptex / "System/Library/PrivateFrameworks/WebGPU.framework").mkdir(parents=True)
            (cryptex / "System/Library/PrivateFrameworks/WebGPU.framework/default.metallib").write_bytes(b"MTLB")

            os_paths = MOD.scan_os_root(root)
            self.assertEqual(
                os_paths,
                [
                    "/Applications/SpringBoard.app/shaders.metallib",
                    "/System/Library/Frameworks/CoreImage.framework/default.metallib",
                ],
            )
            cryptex_paths = MOD.scan_cryptex_os_root(cryptex)
            self.assertEqual(
                cryptex_paths,
                ["/System/Cryptexes/OS/System/Library/PrivateFrameworks/WebGPU.framework/default.metallib"],
            )

            out_file = Path(td) / "out.primelist"
            rc = MOD.main(["--os-root", str(root), "--cryptex-os-root", str(cryptex), "--out", str(out_file)])
            self.assertEqual(rc, 0)
            raw = out_file.read_bytes()
            self.assertNotIn(b"\r", raw)
            self.assertEqual(len(raw.decode("utf-8").splitlines()), 3)
            self.assertEqual(MOD.main(["--validate", str(out_file)]), 0)

    def test_parse_input_list_strict_and_lenient(self) -> None:
        sample = (
            "# comment\r\n"
            "/System/Library/A.metallib\r\n"
            "/System/Library/B.dylib\n"
            "/System/Library/A.metallib\n"
            "relative/C.metallib\n"
        )
        self.assertEqual(MOD.parse_input_list(sample, strict=False), ["/System/Library/A.metallib"])
        with self.assertRaises(ValueError):
            MOD.parse_input_list(sample, strict=True)

    def test_excludes_apple_agx_driver_bundles_by_default(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            inp = Path(td) / "in.txt"
            out_default = Path(td) / "out.primelist"
            out_all = Path(td) / "all.primelist"
            inp.write_text(
                "/System/Library/Extensions/AGXMetalA10.bundle/metal_rt.metallib\n"
                "/System/Library/Frameworks/QuartzCore.framework/default.metallib\n",
                encoding="utf-8",
            )
            self.assertEqual(MOD.main(["--input-list", str(inp), "--out", str(out_default)]), 0)
            self.assertEqual(
                out_default.read_text(encoding="utf-8").splitlines(),
                ["/System/Library/Frameworks/QuartzCore.framework/default.metallib"],
            )
            self.assertEqual(MOD.main(["--input-list", str(inp), "--include-agx-driver", "--out", str(out_all)]), 0)
            self.assertEqual(len(out_all.read_text(encoding="utf-8").splitlines()), 2)


if __name__ == "__main__":
    unittest.main()
