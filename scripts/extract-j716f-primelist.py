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

  # Or scan raw APFS images directly on Linux/Windows without mounting (OS.raw + SystemCryptex DMG):
  python3 scripts/extract-j716f-primelist.py \\
      --os-apfs raw/OS.raw \\
      --cryptex-apfs ipsw/21H461/044-76034-038.dmg \\
      --out build/ipados17-21H461.primelist

  # Normalize & deduplicate an existing path list:
  python3 scripts/extract-j716f-primelist.py --input-list raw.txt --out prime.list

  # Validate an existing primelist before passing --prime-list to pack-j716f-wifi-overlay.py:
  python3 scripts/extract-j716f-primelist.py --validate build/ipados17-21H461.primelist
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path
from typing import BinaryIO

IOS_SCAN_SUBDIRS = ("System/Library", "Applications")
CRYPTEX_OS_PREFIX = "/System/Cryptexes/OS"
AGX_DRIVER_PREFIX = "/System/Library/Extensions/AGXMetal"


def is_valid_metallib_path(path: str) -> bool:
    return (
        path.startswith("/")
        and path.endswith(".metallib")
        and "\n" not in path
        and "\r" not in path
        and ".." not in path.split("/")
    )


def is_apple_agx_driver_library(path: str) -> bool:
    return path.startswith(AGX_DRIVER_PREFIX) or path.startswith(CRYPTEX_OS_PREFIX + AGX_DRIVER_PREFIX)


def _find_apfs_offset(f: BinaryIO) -> int:
    f.seek(0)
    hdr = f.read(4096)
    if len(hdr) >= 36 and hdr[32:36] == b"NXSB":
        return 0
    for sec in (512, 4096):
        f.seek(sec)
        g = f.read(sec)
        if len(g) >= 92 and g[:8] == b"EFI PART":
            pe_lba = struct.unpack_from("<Q", g, 72)[0]
            pe_num = struct.unpack_from("<I", g, 80)[0]
            pe_sz = struct.unpack_from("<I", g, 84)[0]
            f.seek(pe_lba * sec)
            entries = f.read(pe_num * pe_sz)
            for i in range(pe_num):
                e = entries[i * pe_sz : (i + 1) * pe_sz]
                if len(e) < 40 or all(b == 0 for b in e[:16]):
                    continue
                off = struct.unpack_from("<Q", e, 32)[0] * sec
                f.seek(off + 32)
                if f.read(4) == b"NXSB":
                    return off
    raise ValueError("No APFS container (NXSB) found in image")


def scan_apfs_image(image_path: Path, *, runtime_prefix: str = "") -> list[str]:
    """Read-only pure-Python APFS B-tree scanner (supports both standard and Sealed Cryptex volumes)."""
    if not image_path.is_file():
        raise ValueError(f"APFS image does not exist: {image_path}")
    prefix = runtime_prefix.rstrip("/")
    found: set[str] = set()
    with image_path.open("rb") as f:
        base = _find_apfs_offset(f)

        def read_raw(off: int, n: int) -> bytes:
            f.seek(base + off)
            return f.read(n)

        b0 = read_raw(0, 4096)
        bs = struct.unpack_from("<I", b0, 36)[0]
        if bs < 4096 or (bs & (bs - 1)) != 0:
            raise ValueError(f"Unsupported APFS block size {bs} in {image_path}")

        def read_blk(paddr: int) -> bytes:
            return read_raw(paddr * bs, bs)

        xp_blocks = struct.unpack_from("<I", b0, 104)[0]
        xp_base = struct.unpack_from("<Q", b0, 112)[0]
        best_xid = struct.unpack_from("<Q", b0, 16)[0]
        best_nx = b0
        if xp_blocks and not (xp_blocks & 0x80000000):
            for i in range(xp_blocks):
                blk = read_blk(xp_base + i)
                if len(blk) == bs and blk[32:36] == b"NXSB":
                    xid = struct.unpack_from("<Q", blk, 16)[0]
                    if xid >= best_xid:
                        best_xid = xid
                        best_nx = blk

        nx_omap_oid = struct.unpack_from("<Q", best_nx, 160)[0]
        fs_oids = [oid for oid in struct.unpack_from("<100Q", best_nx, 184) if oid != 0]

        def load_omap(omap_paddr: int) -> dict[int, int]:
            tree_paddr = struct.unpack_from("<Q", read_blk(omap_paddr), 48)[0]
            mapping: dict[int, tuple[int, int]] = {}
            stack = [tree_paddr]
            while stack:
                blk = read_blk(stack.pop())
                flags, _level, nkeys = struct.unpack_from("<HHI", blk, 32)
                toc_off, toc_len = struct.unpack_from("<HH", blk, 40)
                is_root, is_leaf = bool(flags & 1), bool(flags & 2)
                ks = 56 + toc_off + toc_len
                ve = bs - (40 if is_root else 0)
                for i in range(nkeys):
                    koff, voff = struct.unpack_from("<HH", blk, 56 + toc_off + i * 4)
                    k = blk[ks + koff : ks + koff + 16]
                    v = blk[ve - voff : ve - voff + (16 if is_leaf else 8)]
                    if is_leaf:
                        oid, xid = struct.unpack_from("<QQ", k, 0)
                        _fl, _sz, pa = struct.unpack_from("<IIQ", v, 0)
                        prev = mapping.get(oid)
                        if prev is None or xid >= prev[0]:
                            mapping[oid] = (xid, pa)
                    else:
                        stack.append(struct.unpack_from("<Q", v, 0)[0])
            return {oid: pa for oid, (_xid, pa) in mapping.items()}

        nx_omap = load_omap(nx_omap_oid)
        for fs_oid in fs_oids:
            vol_pa = nx_omap.get(fs_oid)
            if not vol_pa:
                continue
            vol = read_blk(vol_pa)
            if vol[32:36] != b"APSB":
                continue
            vol_omap = load_omap(struct.unpack_from("<Q", vol, 128)[0])
            children: dict[int, list[tuple[str, int, int]]] = {}
            for _oid, pa in vol_omap.items():
                blk = read_blk(pa)
                if len(blk) != bs:
                    continue
                flags, level, nkeys = struct.unpack_from("<HHI", blk, 32)
                if not (flags & 0x2) or (flags & 0x4) or level != 0 or nkeys == 0 or nkeys > 1024:
                    continue
                toc_off, toc_len = struct.unpack_from("<HH", blk, 40)
                ks = 56 + toc_off + toc_len
                if ks >= bs:
                    continue
                ve = bs - (40 if (flags & 1) else 0)
                for i in range(nkeys):
                    if 56 + toc_off + (i + 1) * 8 > bs:
                        break
                    koff, klen, voff, vlen = struct.unpack_from("<HHHH", blk, 56 + toc_off + i * 8)
                    if ks + koff + klen > bs or ve - voff < 0 or ve - voff + vlen > bs:
                        continue
                    k = blk[ks + koff : ks + koff + klen]
                    v = blk[ve - voff : ve - voff + vlen]
                    if len(k) < 12 or len(v) < 18:
                        continue
                    ot = struct.unpack_from("<Q", k, 0)[0]
                    if ((ot >> 60) & 0xF) != 9:
                        continue
                    pino = ot & ((1 << 60) - 1)
                    nlen = struct.unpack_from("<I", k, 8)[0] & 0x3FF
                    if 12 + nlen > len(k):
                        continue
                    name = k[12 : 12 + nlen].rstrip(b"\x00").decode("utf-8", "replace")
                    cino, _added, dflags = struct.unpack_from("<QQH", v, 0)
                    children.setdefault(pino, []).append((name, cino, dflags & 0xF))

            walk = [(2, "")]
            while walk:
                ino, rel = walk.pop()
                for name, cino, dtype in children.get(ino, ()):
                    if rel == "" and name in (".Trashes", ".Spotlight-V100", ".fseventsd"):
                        continue
                    if rel == "System/Library/Templates/Data" and name in ("private", "Users"):
                        continue
                    child_rel = f"{rel}/{name}" if rel else name
                    if dtype == 4:
                        walk.append((cino, child_rel))
                    elif dtype in (8, 10) and name.endswith(".metallib"):
                        r = child_rel
                        tmpl = "System/Library/Templates/Data/"
                        if not prefix and r.startswith(tmpl):
                            r = r[len(tmpl) :]
                        target = f"{prefix}/{r}"
                        if is_valid_metallib_path(target):
                            found.add(target)
    return sorted(found)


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
    ap.add_argument("--os-apfs", type=Path, help="Raw iPadOS RootFS APFS image (e.g. OS.raw) scanned read-only")
    ap.add_argument("--cryptex-apfs", type=Path, help="Raw iPadOS Cryptex SystemOS APFS image (e.g. 044-76034-038.dmg)")
    ap.add_argument("--input-list", type=Path, help="Existing path list to filter/normalize/deduplicate")
    ap.add_argument("--include-agx-driver", action="store_true", help="Keep Apple AGXMetal*.bundle internal GPU driver libraries")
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

    if not any((args.os_root, args.cryptex_os_root, args.os_apfs, args.cryptex_apfs, args.input_list)):
        ap.error("pass at least one of --os-root, --cryptex-os-root, --os-apfs, --cryptex-apfs, --input-list, or --validate")

    merged: set[str] = set()
    try:
        if args.os_root is not None:
            merged.update(scan_os_root(args.os_root))
        if args.cryptex_os_root is not None:
            merged.update(scan_cryptex_os_root(args.cryptex_os_root))
        if args.os_apfs is not None:
            merged.update(scan_apfs_image(args.os_apfs, runtime_prefix=""))
        if args.cryptex_apfs is not None:
            merged.update(scan_apfs_image(args.cryptex_apfs, runtime_prefix=CRYPTEX_OS_PREFIX))
        if args.input_list is not None:
            merged.update(parse_input_list(args.input_list.read_text(encoding="utf-8"), strict=False))
    except ValueError as exc:
        raise SystemExit(f"extract-j716f-primelist: {exc}") from exc

    if not args.include_agx_driver:
        merged = {p for p in merged if not is_apple_agx_driver_library(p)}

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
