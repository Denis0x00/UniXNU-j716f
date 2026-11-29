#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the TB-J716F CoreAudio AudioServerPlugIn (hal/J716fAudioPlugIn.c) as an
iPadOS 17 arm64 driver bundle, 4 KiB-page ad-hoc signed.

Usage:
  build-j716f-audio-hal.py OUTDIR [TARGET]

Writes OUTDIR/J716fAudio.driver and OUTDIR/trust-audio.json (containing CDHash + SHA-256).
"""
from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AUDIO_INC = ROOT / "package/audio"


def main() -> int:
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    out = Path(sys.argv[1]).resolve()
    target = sys.argv[2] if len(sys.argv) == 3 else "arm64-apple-ios17.0"
    ios_sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    mac_sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()

    bundle = out / "J716fAudio.driver"
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)
    executable = bundle / "J716fAudio"

    with tempfile.TemporaryDirectory() as tmp:
        headers = Path(tmp) / "CoreAudio"
        headers.mkdir()
        for name in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
            (headers / name).symlink_to(
                Path(mac_sdk) / "System/Library/Frameworks/CoreAudio.framework/Headers" / name
            )
        subprocess.run(
            [
                "xcrun", "clang",
                "-target", target,
                "-isysroot", ios_sdk,
                "-I", tmp,
                "-I", str(AUDIO_INC),
                "-O2", "-g0",
                "-Wall", "-Wextra", "-Werror",
                "-bundle", "-fvisibility=hidden",
                "-framework", "CoreFoundation",
                "-framework", "IOKit",
                str(ROOT / "hal/J716fAudioPlugIn.c"),
                "-o", str(executable),
            ],
            check=True,
        )

    shutil.copy(ROOT / "hal/Info.plist", bundle / "Info.plist")
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.j716f.audio",
            str(bundle),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        capture_output=True, text=True, check=True,
    ).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m:
        raise SystemExit(f"No CDHash in codesign output:\n{detail}")
    if not re.search(r"^Page size=4096$", detail, re.M):
        raise SystemExit(f"Expected 4096-byte page size:\n{detail}")
    cdhash = m.group(1)

    hdr = executable.read_bytes()[:16]
    magic = int.from_bytes(hdr[0:4], "little")
    cputype = int.from_bytes(hdr[4:8], "little")
    subtype = int.from_bytes(hdr[8:12], "little") & 0xFFFFFF
    if (magic, cputype, subtype) != (0xFEEDFACF, 0x100000C, 0):
        raise SystemExit(f"Bad Mach-O header: {(hex(magic), hex(cputype), hex(subtype))}")

    meta = {
        "target": target,
        "identifier": "org.unixnu.j716f.audio",
        "cdhash": cdhash,
        "binary_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "binary_bytes": executable.stat().st_size,
        "info_plist_sha256": hashlib.sha256((bundle / "Info.plist").read_bytes()).hexdigest(),
    }
    (out / "trust-audio.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"J716fAudio.driver PASS: cdhash={cdhash} bytes={meta['binary_bytes']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
