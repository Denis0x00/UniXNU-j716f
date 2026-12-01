#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Merge signed arm64-apple-ios17.0 Wi-Fi (unixnu-wpa_supplicant) and optional
Bluetooth (bluetoothd, BlueTool, QcaBTType0.dylib) userland + iPadOS 17 launchd.plist
cache overlay into an existing NGPUADD2 gpuaddon.bin and trust.json.

All IPSW-derived inputs (stock /System/Library/xpc/launchd.plist and bluetoothd) stay
strictly local; never commit merged launchd.plist or binaries into Git.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import plistlib
import struct
import sys
import zlib
from pathlib import Path
from typing import Any

NGPUADD2_MAGIC = b"NGPUADD2"
SHEXP001_MAGIC = b"SHEXP001"
PRIME_LIST_ENTRY = "addons/NativeAdrenoMetal.primelist"
PIPELINE_PACK_ENTRY = "addons/NativeAdrenoMetal.m2vpack"
CACHE_EXPORT_ENTRY = "addons/NativeAdrenoMetal.cacheexport"
SUPPLICANT_JOB_KEY = "/System/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist"
BLUETOOL_JOB_KEY = "/System/Library/LaunchDaemons/com.apple.BlueTool.plist"
STOCK_21H461_LAUNCHD_CDHASH = "1dceadc254af12d78ea5ac8e8c6458dfdae5470e"


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def unpack_ngpuadd2(blob: bytes) -> list[tuple[str, int, bytes]]:
    if len(blob) < 24 or blob[:8] != NGPUADD2_MAGIC:
        raise ValueError("Invalid NGPUADD2 magic")
    count, _reserved, total = struct.unpack_from("<IIQ", blob, 8)
    if total != len(blob):
        raise ValueError(f"NGPUADD2 size mismatch: header={total} actual={len(blob)}")
    at = 24
    entries: list[tuple[str, int, bytes]] = []
    for _ in range(count):
        name_bytes, mode, size, packed = struct.unpack_from("<IIQQ", blob, at)
        at += 24
        name = blob[at : at + name_bytes - 1].decode("utf-8")
        at += (name_bytes + 7) & ~7
        raw = zlib.decompress(blob[at : at + packed])
        if len(raw) != size:
            raise ValueError(f"Decompressed size mismatch for {name}")
        at += (packed + 7) & ~7
        entries.append((name, mode, raw))
    if at != len(blob):
        raise ValueError("Trailing bytes in NGPUADD2")
    return entries


def pack_ngpuadd2(entries: list[tuple[str, int, bytes]]) -> bytes:
    body = bytearray()
    for name, mode, data in entries:
        enc = name.encode("utf-8") + b"\0"
        if len(enc) > 160 or name.startswith("/") or ".." in name.split("/"):
            raise ValueError(f"Bad NGPUADD2 path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed))
        body += pad8(enc)
        body += pad8(packed)
    return NGPUADD2_MAGIC + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)


def build_detached_codesig(
    data: bytes,
    ident: str,
    *,
    version: int = 0x20400,
    flags: int = 0x2,
    page_shift: int = 12,
    runtime: int = 0,
) -> tuple[bytes, str]:
    """Build an Apple ad-hoc SHA-256 detached SuperBlob signature (4 KiB pages)."""
    req_blob = struct.pack(">III", 0xFADE0C01, 12, 0)
    req_hash = hashlib.sha256(req_blob).digest()
    cms_blob = struct.pack(">II", 0xFADE0B01, 8)

    page_size = 1 << page_shift
    n_code = (len(data) + page_size - 1) // page_size
    n_spec = 2  # -2: requirements, -1: info (zero)
    ident_bytes = ident.encode("utf-8") + b"\0"
    hdr_size = 96 if version >= 0x20500 else 88
    ident_off = hdr_size
    hash_off = ident_off + len(ident_bytes) + n_spec * 32
    code_hashes = b"".join(
        hashlib.sha256(data[i * page_size : (i + 1) * page_size]).digest()
        for i in range(n_code)
    )
    special_hashes = req_hash + b"\x00" * 32
    cd_len = hash_off + len(code_hashes)

    hdr = struct.pack(
        ">IIIIIIIIIBBBBIIIIQQQQ",
        0xFADE0C02,
        cd_len,
        version,
        flags,
        hash_off,
        ident_off,
        n_spec,
        n_code,
        len(data) & 0xFFFFFFFF,
        32,
        2,
        0,
        page_shift,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    if version >= 0x20500:
        hdr += struct.pack(">II", runtime, 0)
    assert len(hdr) == hdr_size
    cd = hdr + ident_bytes + special_hashes + code_hashes
    assert len(cd) == cd_len
    cdhash = hashlib.sha256(cd).hexdigest()[:40]

    blobs = [(0x0, cd), (0x2, req_blob), (0x10000, cms_blob)]
    off = 12 + 8 * len(blobs)
    idx = bytearray()
    body = bytearray()
    for slot, blob in blobs:
        idx += struct.pack(">II", slot, off)
        body += blob
        off += len(blob)
    superblob = struct.pack(">III", 0xFADE0CC0, off, len(blobs)) + bytes(idx) + bytes(body)
    return superblob, cdhash


def merge_launchd_cache_bytes(
    orig_plist_bytes: bytes,
    *,
    enable_bt: bool = False,
) -> tuple[bytes, int]:
    original = plistlib.loads(orig_plist_bytes)
    if original.get("VersionNumber") != 7 or "LaunchDaemons" not in original:
        raise ValueError("Unexpected launchd.plist schema (expected VersionNumber=7)")
    jobs = dict(original["LaunchDaemons"])
    if SUPPLICANT_JOB_KEY in jobs:
        raise ValueError(f"launchd.plist already contains {SUPPLICANT_JOB_KEY}")
    jobs[SUPPLICANT_JOB_KEY] = {
        "Label": "org.unixnu.wifi.supplicant",
        "ProgramArguments": [
            "/usr/libexec/unixnu-wpa_supplicant",
            "-Dsheng",
            "-ien0",
            "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf",
            "-q",
            "-s",
        ],
        "RunAtLoad": True,
        "KeepAlive": True,
        "ThrottleInterval": 3,
        "UserName": "root",
        "Umask": 0o77,
        "ProcessType": "Interactive",
    }
    if enable_bt:
        if BLUETOOL_JOB_KEY not in jobs:
            raise ValueError(f"launchd.plist missing {BLUETOOL_JOB_KEY}")
        bt_job = dict(jobs[BLUETOOL_JOB_KEY])
        bt_job["UserName"] = "root"
        bt_job["EnableTransactions"] = True
        bt_job["EnablePressuredExit"] = False
        bt_job["ThrottleInterval"] = 3
        jobs[BLUETOOL_JOB_KEY] = bt_job
    merged = dict(original)
    merged["LaunchDaemons"] = jobs
    out_bytes = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    verify = plistlib.loads(out_bytes)
    if len(verify["LaunchDaemons"]) != len(original["LaunchDaemons"]) + 1:
        raise ValueError("Merged launchd.plist verification failed")
    return out_bytes, len(original["LaunchDaemons"])


def _check_cdhash(value: str, label: str) -> str:
    clean = value.strip().lower()
    if len(clean) != 40:
        raise SystemExit(f"Invalid {label} CDHash (expected 40 hex chars): {value!r}")
    bytes.fromhex(clean)
    return clean


def _check_macho64(data: bytes, label: str) -> None:
    if len(data) < 32 or data[:4] != b"\xcf\xfa\xed\xfe":
        raise SystemExit(f"{label} is not a 64-bit little-endian Mach-O binary")


def normalize_prime_list_bytes(raw: bytes) -> tuple[bytes, int]:
    """Validate and normalize an iPadOS .metallib prime list (LF-only, absolute paths)."""
    text = raw.decode("utf-8")
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    if not lines:
        raise ValueError("prime list is empty")
    for line in lines:
        if not line.startswith("/") or not line.endswith(".metallib") or ".." in line.split("/"):
            raise ValueError(f"invalid .metallib path in prime list: {line!r}")
    unique_sorted = sorted(set(lines))
    return ("\n".join(unique_sorted) + "\n").encode("utf-8"), len(unique_sorted)


def validate_pipeline_pack_bytes(raw: bytes) -> bytes:
    """Validate a SHEXP001 precompiled shader pipeline pack."""
    if len(raw) < 16 or raw[:8] != SHEXP001_MAGIC:
        raise ValueError("pipeline pack must start with SHEXP001 magic (scripts/make-m2vpack.py)")
    return raw


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base-addon", type=Path, required=True)
    ap.add_argument("--base-trust-json", type=Path, required=True)
    ap.add_argument("--supplicant", type=Path, required=True)
    ap.add_argument("--supplicant-cdhash", required=True)
    ap.add_argument("--orig-launchd-plist", type=Path, required=True)
    ap.add_argument("--bt-bluetoothd", type=Path, help="Patched & signed 21H461 bluetoothd")
    ap.add_argument("--bt-bluetoothd-json", type=Path, help="patch-j716f-bluetoothd.py JSON report")
    ap.add_argument("--bt-userland-dir", type=Path, help="Directory with BlueTool, QcaBTType0.dylib, trust-bt.json")
    ap.add_argument("--audio-hal-dir", type=Path, help="Directory with J716fAudio.driver and trust-audio.json")
    ap.add_argument("--prime-list", type=Path, help="Newline-separated absolute iPadOS .metallib paths (PrimeShaders.h)")
    ap.add_argument("--pipeline-pack", type=Path, help="Precompiled SHEXP001 pipeline pack (NativeAdrenoMetal.m2vpack)")
    ap.add_argument("--cache-export", action="store_true", help="Enable NativeAdrenoMetal.cacheexport marker")
    ap.add_argument("--out-addon", type=Path, required=True)
    ap.add_argument("--out-trust-json", type=Path, required=True)
    args = ap.parse_args()

    sup_cdhash = _check_cdhash(args.supplicant_cdhash, "--supplicant-cdhash")

    bt_args = (args.bt_bluetoothd, args.bt_bluetoothd_json, args.bt_userland_dir)
    if any(bt_args) and not all(bt_args):
        raise SystemExit("Pass all of --bt-bluetoothd, --bt-bluetoothd-json, --bt-userland-dir together")
    enable_bt = all(bt_args)

    orig_launchd = args.orig_launchd_plist.read_bytes()
    if hashlib.sha256(orig_launchd).hexdigest() == "f1b99c4e3e738cb1c2622ad82f5e78cd2fbd1f88c8ced13c423aabf91b2b22eb":
        _, check_cdh = build_detached_codesig(
            orig_launchd,
            "launchd-b870d2bfc5324009c3e904a4506f78e102d89b2b",
            version=0x20500,
            flags=0x10002,
            page_shift=12,
            runtime=0x000B0000,
        )
        if check_cdh != STOCK_21H461_LAUNCHD_CDHASH:
            raise SystemExit(f"CodeDirectory self-check failed: got {check_cdh}")

    merged_plist, orig_jobs = merge_launchd_cache_bytes(orig_launchd, enable_bt=enable_bt)
    sig_bytes, cache_cdhash = build_detached_codesig(
        merged_plist,
        "org.unixnu.wifi.launchd-cache",
        version=0x20400,
        flags=0x2,
        page_shift=12,
    )

    drop_names = {
        "wifi-bin/unixnu-wpa_supplicant",
        "etc/wifi/wpa_supplicant.conf",
        "xpc/launchd.plist",
        "xpc/launchd.plist.sig",
        "bluetooth-bin/bluetoothd",
        "bluetooth-bin/BlueTool",
        "bluetooth-bin/QcaBluetooth.runtime",
        "bluetooth-lib/QcaBTType0.dylib",
        "audio/J716fAudio.driver/J716fAudio",
        "audio/J716fAudio.driver/Info.plist",
        "audio/J716fAudio.driver/_CodeSignature/CodeResources",
    }
    if args.prime_list is not None:
        drop_names.add(PRIME_LIST_ENTRY)
    if args.pipeline_pack is not None:
        drop_names.add(PIPELINE_PACK_ENTRY)
    if args.cache_export:
        drop_names.add(CACHE_EXPORT_ENTRY)
    base_entries = unpack_ngpuadd2(args.base_addon.read_bytes())
    filtered = [e for e in base_entries if e[0] not in drop_names]

    sup_bytes = args.supplicant.read_bytes()
    _check_macho64(sup_bytes, "Supplicant")
    conf_bytes = b"# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n"
    filtered.extend([
        ("wifi-bin/unixnu-wpa_supplicant", 0o755, sup_bytes),
        ("etc/wifi/wpa_supplicant.conf", 0o644, conf_bytes),
        ("xpc/launchd.plist", 0o644, merged_plist),
        ("xpc/launchd.plist.sig", 0o644, sig_bytes),
    ])

    bt_cdhashes: dict[str, str] = {}
    if enable_bt:
        btd_bytes = args.bt_bluetoothd.read_bytes()
        _check_macho64(btd_bytes, "bluetoothd")
        btd_report = json.loads(args.bt_bluetoothd_json.read_text(encoding="utf-8"))
        btd_sha = hashlib.sha256(btd_bytes).hexdigest()
        if btd_report.get("output_sha256") != btd_sha:
            raise SystemExit(f"bluetoothd SHA-256 mismatch: {btd_sha} != {btd_report.get('output_sha256')}")
        btd_cdhash = _check_cdhash(btd_report["output_cdhash"], "bluetoothd")

        bt_trust = json.loads((args.bt_userland_dir / "trust-bt.json").read_text(encoding="utf-8"))
        bluetool_bytes = (args.bt_userland_dir / "BlueTool").read_bytes()
        type0_bytes = (args.bt_userland_dir / "QcaBTType0.dylib").read_bytes()
        _check_macho64(bluetool_bytes, "BlueTool")
        _check_macho64(type0_bytes, "QcaBTType0.dylib")
        if hashlib.sha256(bluetool_bytes).hexdigest() != bt_trust.get("bluetool_sha256"):
            raise SystemExit("BlueTool SHA-256 mismatch against trust-bt.json")
        if hashlib.sha256(type0_bytes).hexdigest() != bt_trust.get("type0_sha256"):
            raise SystemExit("QcaBTType0.dylib SHA-256 mismatch against trust-bt.json")
        bluetool_cdhash = _check_cdhash(bt_trust["bluetool_cdhash"], "BlueTool")
        type0_cdhash = _check_cdhash(bt_trust["type0_cdhash"], "QcaBTType0.dylib")

        marker = {
            "target": btd_report.get("target", "ipados-17.7.11-21H461-arm64"),
            "bluetoothd_sha256": btd_sha,
            "bluetool_sha256": bt_trust["bluetool_sha256"],
            "type0_sha256": bt_trust["type0_sha256"],
        }
        marker_bytes = (json.dumps(marker, sort_keys=True) + "\n").encode("utf-8")
        filtered.extend([
            ("bluetooth-lib/QcaBTType0.dylib", 0o755, type0_bytes),
            ("bluetooth-bin/bluetoothd", 0o755, btd_bytes),
            ("bluetooth-bin/BlueTool", 0o755, bluetool_bytes),
            ("bluetooth-bin/QcaBluetooth.runtime", 0o644, marker_bytes),
        ])
        bt_cdhashes = {
            "bt_bluetoothd_cdhash": btd_cdhash,
            "bt_bluetool_cdhash": bluetool_cdhash,
            "bt_type0_cdhash": type0_cdhash,
        }

    audio_cdhash: str | None = None
    if args.audio_hal_dir is not None:
        audio_dir = args.audio_hal_dir
        bundle = audio_dir / "J716fAudio.driver"
        audio_trust = json.loads((audio_dir / "trust-audio.json").read_text(encoding="utf-8"))
        hal_bin = (bundle / "J716fAudio").read_bytes()
        hal_plist = (bundle / "Info.plist").read_bytes()
        _check_macho64(hal_bin, "J716fAudio")
        if hashlib.sha256(hal_bin).hexdigest() != audio_trust.get("binary_sha256"):
            raise SystemExit("J716fAudio SHA-256 mismatch against trust-audio.json")
        audio_cdhash = _check_cdhash(audio_trust["cdhash"], "J716fAudio")
        filtered.extend([
            ("audio/J716fAudio.driver/J716fAudio", 0o755, hal_bin),
            ("audio/J716fAudio.driver/Info.plist", 0o644, hal_plist),
        ])
        code_res = bundle / "_CodeSignature/CodeResources"
        if code_res.is_file():
            filtered.append(("audio/J716fAudio.driver/_CodeSignature/CodeResources", 0o644, code_res.read_bytes()))

    prime_list_count: int | None = None
    prime_list_sha256: str | None = None
    if args.prime_list is not None:
        try:
            prime_bytes, prime_list_count = normalize_prime_list_bytes(args.prime_list.read_bytes())
        except ValueError as exc:
            raise SystemExit(f"--prime-list invalid: {exc}") from exc
        prime_list_sha256 = hashlib.sha256(prime_bytes).hexdigest()
        filtered.append((PRIME_LIST_ENTRY, 0o644, prime_bytes))

    pipeline_pack_sha256: str | None = None
    if args.pipeline_pack is not None:
        try:
            pack_bytes = validate_pipeline_pack_bytes(args.pipeline_pack.read_bytes())
        except ValueError as exc:
            raise SystemExit(f"--pipeline-pack invalid: {exc}") from exc
        pipeline_pack_sha256 = hashlib.sha256(pack_bytes).hexdigest()
        filtered.append((PIPELINE_PACK_ENTRY, 0o644, pack_bytes))

    if args.cache_export:
        filtered.append((CACHE_EXPORT_ENTRY, 0o644, b"1\n"))

    filtered.sort(key=lambda item: item[0])
    merged_addon = pack_ngpuadd2(filtered)
    args.out_addon.parent.mkdir(parents=True, exist_ok=True)
    args.out_addon.write_bytes(merged_addon)

    trust: dict[str, Any] = json.loads(args.base_trust_json.read_text(encoding="utf-8"))
    extras = set(trust.get("extra_cdhashes", []))
    extras.add(sup_cdhash)
    extras.add(cache_cdhash)
    for v in bt_cdhashes.values():
        extras.add(v)
    if audio_cdhash is not None:
        extras.add(audio_cdhash)
    trust["extra_cdhashes"] = sorted(extras)
    trust["wifi_supplicant_cdhash"] = sup_cdhash
    trust["wifi_launchd_cache_cdhash"] = cache_cdhash
    for k, v in bt_cdhashes.items():
        trust[k] = v
    if audio_cdhash is not None:
        trust["audio_hal_cdhash"] = audio_cdhash
    if prime_list_count is not None and prime_list_sha256 is not None:
        trust["shader_prime_list_count"] = prime_list_count
        trust["shader_prime_list_sha256"] = prime_list_sha256
    if pipeline_pack_sha256 is not None:
        trust["shader_pipeline_pack_sha256"] = pipeline_pack_sha256
    if args.cache_export:
        trust["shader_cache_export"] = True
    args.out_trust_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_trust_json.write_text(json.dumps(trust, indent=2) + "\n", encoding="utf-8")

    print(f"MERGED_LAUNCHD_JOBS {orig_jobs} -> {orig_jobs + 1} ({len(merged_plist)} B, bt={enable_bt}, audio={audio_cdhash is not None})")
    print(f"LAUNCHD_CACHE_CDHASH {cache_cdhash}")
    print(f"SUPPLICANT_CDHASH {sup_cdhash}")
    for k, v in bt_cdhashes.items():
        print(f"{k.upper()} {v}")
    if audio_cdhash is not None:
        print(f"AUDIO_HAL_CDHASH {audio_cdhash}")
    print(f"OUT_ADDON {args.out_addon} ({len(merged_addon)} B, {len(filtered)} entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
