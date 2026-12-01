#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract or validate the iPadOS 17 .metallib inventory for AdrenoMetal shader pre-warming.

Generates a deterministic, LF-only NativeAdrenoMetal.primelist consumed by
drivers/AdrenoMetal/PrimeShaders.h inside backboardd on iPadOS 17.7.11 (21H461).
Without a primelist beside NativeAdrenoMetal.bundle, backboardd's sandbox blocks
directory enumeration (discovering only ~8 of ~166 .metallib files and stalling a
CPU core during recursive probing).

Examples:
  # Scan an extracted/mounted iPadOS 17 rootfs and optional Cryptex OS volume:
  python3 scripts/extract-j716f-primelist.py \\
      --os-root /mnt/ipados-root \\
      --cryptex-os-root /mnt/ipados-cryptex-os \\
      --out build/ipados17-21H461.primelist

  # Normalize & deduplicate an existing path list:
  python3 scripts/extract-j716f-primelist.py --input-list raw.txt --out prime.list

  # Validate an existing primelist before passing --prime-list to pack-j716f-wifi-overlay.py:
  python3 scripts/extract-j716f-primelist.py --validate build/ipados17-21H461.primelist
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

IOS_SCAN_SUBDIRS = ("System/Library", "Applications")
CRYPTEX_OS_PREFIX = "/System/Cryptexes/OS"


def is_valid_metallib_path(path: str) -> bool:
    return (
        path.startswith("/")
        and path.endswith(".metallib")
        and "\n" not in path
        and "\r" not in path
        and ".." not in path.split("/")
    )


def scan_os_root(os_root: Path) -> list[str]:
    if not os_root.is_dir():
        raise ValueError(f"--os-root is not a directory: {os_root}")
    found: set[str] = set()
    for sub in IOS_SCAN_SUBDIRS:
        base = os_root / sub
        if not base.is_dir():
            continue
        for item in base.rglob("*.metallib"):
            if item.is_file() or item.is_symlink():
                rel = item.relative_to(os_root).as_posix()
                target = "/" + rel.lstrip("/")
                if is_valid_metallib_path(target):
                    found.add(target)
    return sorted(found)


def scan_cryptex_os_root(cryptex_root: Path) -> list[str]:
    if not cryptex_root.is_dir():
        raise ValueError(f"--cryptex-os-root is not a directory: {cryptex_root}")
    found: set[str] = set()
    base = cryptex_root / "System/Library"
    if base.is_dir():
        for item in base.rglob("*.metallib"):
            if item.is_file() or item.is_symlink():
                rel = item.relative_to(cryptex_root).as_posix()
                target = f"{CRYPTEX_OS_PREFIX}/{rel.lstrip('/')}"
                if is_valid_metallib_path(target):
                    found.add(target)
    return sorted(found)


def parse_input_list(raw: str, *, strict: bool = False) -> list[str]:
    found: set[str] = set()
    for idx, line in enumerate(raw.splitlines(), start=1):
        clean = line.strip()
        if not clean or clean.startswith("#"):
            continue
        if not is_valid_metallib_path(clean):
            if strict:
                raise ValueError(f"line {idx}: invalid .metallib path {clean!r}")
            continue
        found.add(clean)
    return sorted(found)


def summarize_paths(paths: list[str]) -> dict[str, int]:
    sys_lib = sum(1 for p in paths if p.startswith("/System/Library/"))
    apps = sum(1 for p in paths if p.startswith("/Applications/"))
    cryptex = sum(1 for p in paths if p.startswith(CRYPTEX_OS_PREFIX + "/"))
    other = len(paths) - sys_lib - apps - cryptex
    return {
        "total": len(paths),
        "system_library": sys_lib,
        "applications": apps,
        "cryptex_os": cryptex,
        "other": other,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--os-root", type=Path, help="Mounted or extracted iPadOS rootfs directory")
    ap.add_argument("--cryptex-os-root", type=Path, help="Mounted or extracted iPadOS Cryptex OS directory")
    ap.add_argument("--input-list", type=Path, help="Existing path list to filter/normalize/deduplicate")
    ap.add_argument("--validate", type=Path, help="Strictly validate an existing primelist file and exit")
    ap.add_argument("--out", type=Path, help="Output file path (LF-only); prints to stdout if omitted")
    args = ap.parse_args(argv)

    if args.validate is not None:
        raw = args.validate.read_text(encoding="utf-8")
        try:
            paths = parse_input_list(raw, strict=True)
        except ValueError as exc:
            raise SystemExit(f"primelist validation failed: {exc}") from exc
        if not paths:
            raise SystemExit("primelist validation failed: file contains no .metallib paths")
        stats = summarize_paths(paths)
        print(
            f"extract-j716f-primelist: VALID ({stats['total']} libraries: "
            f"system_library={stats['system_library']}, applications={stats['applications']}, "
            f"cryptex_os={stats['cryptex_os']}, other={stats['other']})"
        )
        return 0

    if not any((args.os_root, args.cryptex_os_root, args.input_list)):
        ap.error("pass at least one of --os-root, --cryptex-os-root, --input-list, or --validate")

    merged: set[str] = set()
    try:
        if args.os_root is not None:
            merged.update(scan_os_root(args.os_root))
        if args.cryptex_os_root is not None:
            merged.update(scan_cryptex_os_root(args.cryptex_os_root))
        if args.input_list is not None:
            merged.update(parse_input_list(args.input_list.read_text(encoding="utf-8"), strict=False))
    except ValueError as exc:
        raise SystemExit(f"extract-j716f-primelist: {exc}") from exc

    ordered = sorted(merged)
    if not ordered:
        raise SystemExit("extract-j716f-primelist: no .metallib files found")

    payload = "\n".join(ordered) + "\n"
    stats = summarize_paths(ordered)
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(payload.encode("utf-8"))
        print(
            f"extract-j716f-primelist: wrote {args.out} ({stats['total']} libraries: "
            f"system_library={stats['system_library']}, applications={stats['applications']}, "
            f"cryptex_os={stats['cryptex_os']}, other={stats['other']})"
        )
    else:
        sys.stdout.write(payload)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
