#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One-Command Tier 1 ARM64e Rootfs / IPSW / Prelink / dyld_shared_cache Pipeline.

Walks an extracted IPSW, iPadOS/macOS rootfs, or prelink staging directory, discovers all
ARM64e Mach-O binaries (thin 64-bit, Universal FAT, MH_FILESET kernelcaches, primary
`dyld_shared_cache_arm64e`, and split `.01`/`.02`/`.symbols` subcaches), applies
`scripts/rewrite-arm64e-pac.py` in parallel, and emits a deterministic JSON manifest with:
  - Pre/post SHA-256 checksums for every discovered binary
  - Per-file & aggregate rewritten (`pac`, `ldapr`, `pstate`), `fallback` (Tier 3), and
    `hint_nop_native` counts
  - Exact re-signing & trust-cache regeneration recipe (`codesign`, `ldid`, `trustcache`)
    for modified signed Mach-Os

Safety:
  - Defaults to `--dry-run` unless `--output-dir` or `--in-place` is explicitly passed.
  - Never follows symlinks (preserves symlink structure untouched).
  - Hard-refuses to write anywhere inside `/run/media/eslam/linux/woa/`.
"""
from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import json
import os
from pathlib import Path
import struct
import sys

SCRIPT_DIR = Path(__file__).resolve().parent
REWRITER_PATH = SCRIPT_DIR / "rewrite-arm64e-pac.py"


def _load_rewriter():
    spec = importlib.util.spec_from_file_location("rewrite_arm64e_pac", REWRITER_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to load {REWRITER_PATH}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


REWRITER = _load_rewriter()

SNIFF_MAGICS_LE = {REWRITER.MH_MAGIC_64}
SNIFF_MAGICS_BE = {REWRITER.FAT_MAGIC, REWRITER.FAT_MAGIC_64}


def assert_not_readonly_woa(path: Path) -> None:
    resolved = path.resolve()
    woa_root = Path("/run/media/eslam/linux/woa").resolve()
    if resolved == woa_root or woa_root in resolved.parents:
        raise PermissionError(f"Refusing to write inside read-only reference directory: {resolved}")


def sniff_candidate_kind(path: Path) -> str | None:
    """Fast header-only magic check returning candidate container kind or None."""
    try:
        with path.open("rb") as f:
            hdr = f.read(32)
    except OSError:
        return None
    if len(hdr) < 16:
        return None
    if hdr[:7] == REWRITER.DYLD_CACHE_PREFIX and b"arm64e" in hdr[:16]:
        if path.name.endswith(".symbols"):
            return "dyld_shared_subcache_symbols"
        return "dyld_shared_cache"
    magic_be = struct.unpack_from(">I", hdr, 0)[0]
    if magic_be in SNIFF_MAGICS_BE:
        return "fat"
    magic_le = struct.unpack_from("<I", hdr, 0)[0]
    if magic_le in SNIFF_MAGICS_LE and len(hdr) >= 32:
        cputype, _sub, filetype = struct.unpack_from("<III", hdr, 4)
        if cputype != REWRITER.CPU_TYPE_ARM64:
            return None
        return "fileset" if filetype == 0xC else "macho64"
    return None


def discover_candidates(root: Path) -> list[tuple[Path, str]]:
    """Deterministically discover all Mach-O / fileset / dyld_shared_cache files under `root`."""
    found: list[tuple[Path, str]] = []
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        filenames.sort()
        for name in filenames:
            p = Path(dirpath) / name
            if p.is_symlink() or not p.is_file():
                continue
            kind = sniff_candidate_kind(p)
            if kind is not None:
                found.append((p, kind))
    return found


def build_resign_recipe(modified_signed_relpaths: list[str], modified_caches_relpaths: list[str]) -> dict:
    """Generate actionable re-signing & trustcache regeneration commands for modified binaries."""
    sorted_signed = sorted(modified_signed_relpaths)
    sorted_caches = sorted(modified_caches_relpaths)
    return {
        "modified_signed_macho_count": len(sorted_signed),
        "modified_shared_cache_count": len(sorted_caches),
        "signed_binaries": sorted_signed,
        "shared_caches": sorted_caches,
        "macos_codesign_commands": [
            f"codesign --force --sign - --preserve-metadata=entitlements,flags '{rel}'"
            for rel in sorted_signed
        ],
        "linux_ldid_commands": [
            f"ldid -S -M '{rel}'"
            for rel in sorted_signed
        ],
        "trustcache_recipe": [
            "# 1. Ad-hoc re-sign every modified signed Mach-O above (preserve entitlements).",
            "# 2. Rebuild static trustcache covering all modified executables/dylibs:",
            "pyimg4 im4p create -i trustcache.raw -o trustcache.im4p -f trst",
            "#    or with trustcache-cli / img4tool:",
            "trustcache create -v 1 trustcache.raw <staged-rootfs-dir>",
            "# 3. Note: dyld_shared_cache files are not individually codesigned on disk; update the",
            "#    root filesystem seal / Preboot hash (or boot with AMFI/seal disabled in UniXNU).",
        ],
    }


def _process_one(
    src: Path,
    rel: str,
    *,
    output_dir: Path | None,
    in_place: bool,
    dry_run: bool,
    verify: bool,
    allow_arm64: bool,
    scan_ldr_literals: bool,
) -> dict:
    dst = None if (dry_run or in_place) else (output_dir / rel if output_dir is not None else None)
    try:
        rep = REWRITER.rewrite_macho_file(
            src,
            dst,
            in_place=in_place,
            dry_run=dry_run,
            verify=verify,
            allow_arm64=allow_arm64,
            scan_ldr_literals=scan_ldr_literals,
        )
        return {
            "relative_path": rel,
            "status": "ok",
            "container": rep["container"],
            "input_size": rep["input_size"],
            "input_sha256": rep["input_sha256"],
            "output_sha256": rep["output_sha256"],
            "modified": rep["rewritten_total"] > 0 and not dry_run,
            "would_modify": rep["rewritten_total"] > 0,
            "verified": rep["verified"],
            "has_code_signature": rep["has_code_signature"],
            "slices_eligible": rep["slices_eligible"],
            "slices_total": rep["slices_total"],
            "sections_scanned": rep["sections_scanned"],
            "instructions_scanned": rep["instructions_scanned"],
            "words_excluded": rep["words_excluded"],
            "rewritten_total": rep["rewritten_total"],
            "rewritten_pac_total": rep["rewritten_pac_total"],
            "rewritten_ldapr_total": rep["rewritten_ldapr_total"],
            "rewritten_pstate_total": rep["rewritten_pstate_total"],
            "fallback_total": rep["fallback_total"],
            "hint_nop_native_total": rep["hint_nop_native_total"],
            "rewritten_by_opcode": rep["rewritten_by_opcode"],
            "fallback_by_opcode": rep["fallback_by_opcode"],
            "hint_by_opcode": rep["hint_by_opcode"],
        }
    except Exception as exc:
        return {
            "relative_path": rel,
            "status": "error",
            "error": str(exc),
        }


def prepare_rootfs(
    rootfs: Path,
    *,
    output_dir: Path | None = None,
    in_place: bool = False,
    dry_run: bool = False,
    verify: bool = False,
    allow_arm64: bool = False,
    scan_ldr_literals: bool = True,
    jobs: int = 1,
    manifest_path: Path | None = None,
) -> dict:
    if not rootfs.is_dir():
        raise FileNotFoundError(f"Rootfs staging directory does not exist: {rootfs}")
    if in_place and output_dir is not None:
        raise ValueError("--in-place and --output-dir are mutually exclusive")
    if not dry_run:
        if in_place:
            assert_not_readonly_woa(rootfs)
        elif output_dir is not None:
            assert_not_readonly_woa(output_dir)
        else:
            dry_run = True
    if manifest_path is not None:
        assert_not_readonly_woa(manifest_path)

    candidates = discover_candidates(rootfs)
    rel_items = [(p, p.relative_to(rootfs).as_posix()) for p, _kind in candidates]

    workers = max(1, int(jobs))
    if workers == 1 or len(rel_items) <= 1:
        entries = [
            _process_one(
                p,
                rel,
                output_dir=output_dir,
                in_place=in_place,
                dry_run=dry_run,
                verify=verify,
                allow_arm64=allow_arm64,
                scan_ldr_literals=scan_ldr_literals,
            )
            for p, rel in rel_items
        ]
    else:
        with ThreadPoolExecutor(max_workers=workers) as ex:
            futs = [
                ex.submit(
                    _process_one,
                    p,
                    rel,
                    output_dir=output_dir,
                    in_place=in_place,
                    dry_run=dry_run,
                    verify=verify,
                    allow_arm64=allow_arm64,
                    scan_ldr_literals=scan_ldr_literals,
                )
                for p, rel in rel_items
            ]
            entries = [f.result() for f in futs]

    entries.sort(key=lambda e: e["relative_path"])

    rewritten_by_op: Counter[str] = Counter()
    fallback_by_op: Counter[str] = Counter()
    hint_by_op: Counter[str] = Counter()
    containers: Counter[str] = Counter()
    modified_signed: list[str] = []
    modified_caches: list[str] = []
    errors: list[dict] = []

    totals = {
        "files_discovered": len(entries),
        "files_ok": 0,
        "files_error": 0,
        "files_modified": 0,
        "files_would_modify": 0,
        "instructions_scanned": 0,
        "words_excluded": 0,
        "rewritten_total": 0,
        "rewritten_pac_total": 0,
        "rewritten_ldapr_total": 0,
        "rewritten_pstate_total": 0,
        "fallback_total": 0,
        "hint_nop_native_total": 0,
    }

    for e in entries:
        if e["status"] != "ok":
            totals["files_error"] += 1
            errors.append(e)
            continue
        totals["files_ok"] += 1
        containers[e["container"]] += 1
        if e["modified"]:
            totals["files_modified"] += 1
        if e["would_modify"]:
            totals["files_would_modify"] += 1
            if e["container"].startswith("dyld_shared"):
                modified_caches.append(e["relative_path"])
            elif e["has_code_signature"]:
                modified_signed.append(e["relative_path"])
        totals["instructions_scanned"] += e["instructions_scanned"]
        totals["words_excluded"] += e["words_excluded"]
        totals["rewritten_total"] += e["rewritten_total"]
        totals["rewritten_pac_total"] += e["rewritten_pac_total"]
        totals["rewritten_ldapr_total"] += e["rewritten_ldapr_total"]
        totals["rewritten_pstate_total"] += e["rewritten_pstate_total"]
        totals["fallback_total"] += e["fallback_total"]
        totals["hint_nop_native_total"] += e["hint_nop_native_total"]
        rewritten_by_op.update(e["rewritten_by_opcode"])
        fallback_by_op.update(e["fallback_by_opcode"])
        hint_by_op.update(e["hint_by_opcode"])

    manifest = {
        "schema_version": 1,
        "tool": "prepare-arm64e-rootfs.py",
        "rootfs": str(rootfs),
        "output_dir": str(output_dir) if output_dir is not None else None,
        "in_place": in_place,
        "dry_run": dry_run,
        "verify": verify,
        "allow_arm64": allow_arm64,
        "jobs": workers,
        "containers": dict(sorted(containers.items())),
        "totals": totals,
        "rewritten_by_opcode": dict(sorted(rewritten_by_op.items())),
        "fallback_by_opcode": dict(sorted(fallback_by_op.items())),
        "hint_by_opcode": dict(sorted(hint_by_op.items())),
        "resign_recipe": build_resign_recipe(modified_signed, modified_caches),
        "errors": errors,
        "files": entries,
    }

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")

    return manifest


def _format_summary(m: dict, show_stats: bool) -> str:
    t = m["totals"]
    mode = "DRY-RUN" if m["dry_run"] else ("VERIFIED" if m["verify"] else "OK")
    lines = [
        f"[arm64e-rootfs] {mode}: {m['rootfs']} "
        f"(files={t['files_ok']}/{t['files_discovered']} err={t['files_error']}, "
        f"would_modify={t['files_would_modify']}, modified={t['files_modified']}, "
        f"rewritten={t['rewritten_total']} "
        f"[pac={t['rewritten_pac_total']}, ldapr={t['rewritten_ldapr_total']}, pstate={t['rewritten_pstate_total']}], "
        f"fallback={t['fallback_total']}, hint_native={t['hint_nop_native_total']})"
    ]
    if show_stats:
        if m["containers"]:
            lines.append("  containers: " + ", ".join(f"{k}={v}" for k, v in m["containers"].items()))
        if m["rewritten_by_opcode"]:
            lines.append("  rewritten : " + ", ".join(f"{k}={v}" for k, v in m["rewritten_by_opcode"].items()))
        if m["fallback_by_opcode"]:
            lines.append("  fallback  : " + ", ".join(f"{k}={v}" for k, v in m["fallback_by_opcode"].items()))
        rr = m["resign_recipe"]
        lines.append(
            f"  resign    : signed_macho={rr['modified_signed_macho_count']}, "
            f"shared_caches={rr['modified_shared_cache_count']}"
        )
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="One-command Tier 1 ARM64e rootfs / IPSW / prelink / dyld_shared_cache PAC rewriter."
    )
    ap.add_argument("rootfs", type=Path, help="Extracted IPSW / rootfs / prelink staging directory")
    ap.add_argument("-o", "--output-dir", type=Path, default=None, help="Output directory for rewritten binaries")
    ap.add_argument("--in-place", action="store_true", help="Rewrite binaries in place inside rootfs")
    ap.add_argument("--dry-run", action="store_true", help="Scan and report without modifying any binaries (default)")
    ap.add_argument("--stats", action="store_true", help="Print detailed container/opcode/resign breakdown")
    ap.add_argument("--verify", action="store_true", help="Verify zero remaining rewritable instructions per binary")
    ap.add_argument("--json", action="store_true", dest="as_json", help="Print full JSON manifest to stdout")
    ap.add_argument("--manifest", type=Path, default=None, help="Write JSON manifest + resign recipe to file")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1, help="Parallel worker count")
    ap.add_argument("--allow-arm64", action="store_true", help="Also scan CPU_SUBTYPE_ARM64_ALL/V8 slices/prelinks")
    ap.add_argument("--no-ldr-literal-scan", action="store_true", help="Disable PC-relative LDR (literal) target guard")
    args = ap.parse_args(argv)

    dry_run = args.dry_run or (not args.in_place and args.output_dir is None)
    try:
        manifest = prepare_rootfs(
            args.rootfs,
            output_dir=args.output_dir,
            in_place=args.in_place,
            dry_run=dry_run,
            verify=args.verify,
            allow_arm64=args.allow_arm64,
            scan_ldr_literals=not args.no_ldr_literal_scan,
            jobs=args.jobs,
            manifest_path=args.manifest,
        )
    except (ValueError, RuntimeError, PermissionError, FileNotFoundError) as exc:
        print(f"[arm64e-rootfs] FAIL: {exc}", file=sys.stderr)
        return 1

    if args.as_json:
        print(json.dumps(manifest, indent=2))
    else:
        print(_format_summary(manifest, args.stats))

    return 1 if manifest["totals"]["files_error"] > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
