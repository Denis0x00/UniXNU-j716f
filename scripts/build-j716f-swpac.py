#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the J716F arm64e Software PAC kernel archive (Tier 2 + Tier 3).

The SW-PAC sources are compiled with the exact IOKit C++ command line recorded by the
current XNU build (arm64e, 4 KiB pages, matching SDK), then archived as
build/j716f-swpac/libJ716fSwPac.a for the kernel link (force-loaded through
CONFIG_XNU_EXTRA_LD_ARCHIVES).
"""
from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import check_object  # noqa: E402

OUT = ROOT / "build/j716f-swpac"
SRC = ROOT / "kits/j716f/swpac"
SOURCES = (
    "PipaSwPacPatcher.cpp",
    "PipaSwPac.cpp",
    "J716fSwPacSupport.cpp",
)
EXTRA_FLAGS = [
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-unused-parameter",
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion",
    "-Wno-deprecated-anon-enum-enum-conversion",
    "-Wno-deprecated-volatile",
    "-Wno-unnecessary-virtual-specifier",
    "-Wno-missing-designated-field-initializers",
    "-Wno-unknown-warning-option",
    "-Wno-unused-but-set-global",
]


def run(command, cwd, log):
    result = subprocess.run(
        [str(arg) for arg in command],
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    log.write_text(result.stdout, encoding="utf-8")
    if result.returncode:
        raise SystemExit(
            "build-j716f-swpac: command failed\n"
            + " ".join(str(arg) for arg in command)
            + "\n"
            + result.stdout[-6000:]
        )


def command_for(record: dict, source: Path, output: Path) -> list[str]:
    arguments = record["arguments"]
    command: list[str] = []
    index = 0
    replaced_input = False
    while index < len(arguments):
        value = arguments[index]
        if value == record["file"]:
            command.append(str(source))
            replaced_input = True
        elif value == "-o":
            command.extend(["-o", str(output)])
            index += 1
        elif value in ("-MF", "-MT", "-MQ", "-MJ"):
            index += 1
        elif value == "-Xclang" and index + 1 < len(arguments) and arguments[index + 1].startswith("-W"):
            index += 1
        elif value.startswith("-W"):
            pass
        else:
            command.append(value)
        index += 1
    if not replaced_input:
        raise SystemExit(f"compile record input {record['file']} not found in arguments")
    command.extend(EXTRA_FLAGS)
    command.extend(["-I", str(source.parent)])
    osfmk = ROOT / ".cache/xnu-work/osfmk"
    if osfmk.is_dir():
        command.extend(["-I", str(osfmk)])
    return command


def main() -> int:
    if not SRC.is_dir():
        raise SystemExit(f"missing SW-PAC source directory {SRC}")
    record_path = (
        ROOT
        / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    if not record_path.is_file():
        raise SystemExit(f"missing XNU compile record {record_path}; run the kernel bootstrap first")
    record = json.loads(record_path.read_text(encoding="utf-8").strip().rstrip(","))
    record_directory = Path(record["directory"]).resolve()

    OUT.mkdir(parents=True, exist_ok=True)
    objects: list[Path] = []
    sources_sha: dict[str, str] = {}
    for name in SOURCES:
        source = SRC / name
        if not source.is_file():
            raise SystemExit(f"missing source {source}")
        obj = OUT / (source.stem + ".o")
        log = OUT / (source.stem + "-compile.log")
        command = command_for(record, source, obj)
        run(command, record_directory, log)
        data = obj.read_bytes()
        check_object(data, obj.name)
        sources_sha[name] = hashlib.sha256(source.read_bytes()).hexdigest()
        objects.append(obj)

    archive = OUT / "libJ716fSwPac.a"
    temporary = OUT / "libJ716fSwPac.new.a"
    temporary.unlink(missing_ok=True)
    run(["xcrun", "ar", "rcs", temporary, *objects], ROOT, OUT / "archive.log")
    temporary.replace(archive)
    report = {
        "schema_version": 1,
        "archive": archive.name,
        "archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
        "source_sha256": sources_sha,
        "upstream": "UniXNU-pipa-macos27 package/ (SW-PAC Tier 2 + Tier 3)",
    }
    (OUT / "build-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(
        f"j716f swpac: built {archive.relative_to(ROOT)} "
        f"({len(objects)} objects, sha256={report['archive_sha256'][:16]}…)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
