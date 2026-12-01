#!/usr/bin/env python3
"""TB-J716F prelink wrapper adding !bundle.id exclusions to classic native_prelink.

Mirrors upstream UniXNU kits/XnuPrelink/fileset_emit.py (!bundle.id exclusion and
non-root personality stripping) for iPadOS 17.7.11 (21H461) static MH_EXECUTE
prelink without modifying upstream UniXNU core files.

Excluded kexts may only be referenced via GOT slots (e.g. OSDynamicCast metaclass
pointers); each such GOT slot is strictly verified and rebound to the native
kernel symbol `_j716f_excluded_metaclass_slot` (a read-only NULL pointer slot so
`ldr x8, [got]; ldr x1, [x8]; bl safeMetaCast` safely yields NULL).
"""
from __future__ import annotations

import argparse
from bisect import bisect_right
import hashlib
import json
from pathlib import Path
import struct
import sys

TREE_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TREE_ROOT / 'kits/XnuPrelink'))

import emit_prelink as ep  # noqa: E402
import native_prelink as np  # noqa: E402

EXCLUDED_METACLASS_SYMBOL = '_j716f_excluded_metaclass_slot'


def _is_got_site(module: dict, site: int) -> bool:
    for segment in module['segments']:
        if segment['name'] not in ('__DATA_CONST', '__DATA'):
            continue
        for section in segment['sections']:
            if section['name'] in ('__got', '__auth_got') and section['va'] <= site < section['va'] + section['size']:
                return True
    return False


def plan_with_exclusions(native_data: bytes, original_data: bytes, roots: list[str], slide: int) -> dict:
    if slide % 4096:
        raise ValueError('Rebasing must preserve native 4K alignment')
    native, original = np.macho(native_data), np.macho(original_data)
    if native['kind'] != 2 or original['kind'] != 2:
        raise ValueError('Expected MH_EXECUTE kernel images')

    excluded = {root[1:] for root in roots if root.startswith('!')}
    include_roots = [root for root in roots if not root.startswith('!')]

    parent = original['segments']
    info = next(s for s in parent if s['name'] == '__PRELINK_INFO')
    at = np.backed_offset(parent, info['va'], info['filesize'], len(original_data))
    metadata = np.unserialize_xml(original_data[at : at + info['filesize']])
    entries = {}
    for entry in metadata['_PrelinkInfoDictionary']:
        identifier = entry['CFBundleIdentifier']
        if identifier in entries:
            raise ValueError('Duplicate prelink identifier')
        entries[identifier] = entry

    selected, interfaces = set(), set()
    pending = list(include_roots)
    while pending:
        identifier = pending.pop()
        if identifier in selected or identifier in interfaces or identifier in excluded:
            continue
        if identifier not in entries:
            raise ValueError(f'Missing declared dependency {identifier}')
        entry = entries[identifier]
        if entry.get('OSKernelResource') is True:
            interfaces.add(identifier)
            continue
        selected.add(identifier)
        pending.extend(entry.get('OSBundleLibraries') or {})

    owned, modules = [], {}
    for identifier, entry in entries.items():
        if entry.get('OSKernelResource') is True:
            continue
        va = entry.get('_PrelinkExecutableLoadAddr')
        if va is None or not entry.get('_PrelinkExecutableSize'):
            continue
        header = np.backed_offset(parent, va, 32, len(original_data))
        module = np.macho(original_data, header)
        if module['kind'] != 11:
            raise ValueError('Expected MH_KEXT_BUNDLE component')
        modules[identifier] = module
        for segment in module['segments']:
            if segment['size'] and segment['name'] != '__LINKEDIT':
                owned.append((segment['va'], segment['va'] + segment['size'], identifier, segment))

    codeless = selected - modules.keys()
    for identifier in codeless:
        entry = entries[identifier]
        executable_keys = (
            'CFBundleExecutable',
            '_PrelinkExecutableLoadAddr',
            '_PrelinkExecutableSourceAddr',
            '_PrelinkExecutableSize',
            '_PrelinkKmodInfo',
        )
        if any(key in entry for key in executable_keys):
            raise ValueError('Codeless component must contain no executable fields: ' + identifier)

    owned.sort(key=lambda item: item[:3])
    for left, right in zip(owned, owned[1:]):
        if left[1] > right[0]:
            raise ValueError(f'Overlapping component extents: {left[2]} and {right[2]}')
    starts = [item[0] for item in owned]

    def owner(address: int):
        index = bisect_right(starts, address) - 1
        return owned[index] if index >= 0 and address < owned[index][1] else None

    native_symbols: dict[str, set[int]] = {}
    for address, names in np.exports(native_data, native).items():
        for name in names:
            native_symbols.setdefault(name, set()).add(address)
    original_symbols = np.exports(original_data, original)

    excluded_slot_va = None
    if excluded:
        slot_addrs = native_symbols.get(EXCLUDED_METACLASS_SYMBOL, set())
        if len(slot_addrs) != 1:
            raise ValueError(
                f'Excluded bundles {sorted(excluded)} require exactly one native {EXCLUDED_METACLASS_SYMBOL} export'
            )
        excluded_slot_va = next(iter(slot_addrs))

    packed = metadata['_PrelinkLinkKASLROffsets']
    (count,) = struct.unpack_from('<I', packed)
    if len(packed) != 4 + count * 4:
        raise ValueError('Invalid pointer-table extent')
    offsets = struct.unpack_from(f'<{count}I', packed, 4)
    if len(set(offsets)) != count:
        raise ValueError('Duplicate pointer relocation site')
    base = next(s['va'] for s in parent if s['name'] == '__PRELINK_TEXT')

    bindings = []
    excluded_bindings = []
    for offset in offsets:
        site = base + offset
        source = owner(site)
        if source is None or source[2] not in selected:
            continue
        if source != owner(site + 7):
            raise ValueError('Pointer spans component extent')
        (target,) = struct.unpack_from('<Q', original_data, np.backed_offset(parent, site, 8, len(original_data)))
        destination = owner(target)
        if destination:
            if destination[2] in excluded:
                if not _is_got_site(modules[source[2]], site):
                    raise ValueError(
                        f'Non-GOT pointer from {source[2]} at {site:#x} into excluded {destination[2]} ({target:#x})'
                    )
                replacement = excluded_slot_va
                kind = 'excluded_metaclass'
                excluded_bindings.append(
                    {
                        'source': source[2],
                        'excluded_target': destination[2],
                        'old_site': hex(site),
                        'old_target': hex(target),
                        'new_target': hex(replacement),
                    }
                )
            elif destination[2] not in selected:
                raise ValueError(f'Undeclared pointer dependency {destination[2]} from {source[2]}')
            else:
                replacement = target + slide
                kind = 'component'
        else:
            replacement = np.unique_kernel_binding(target, original_symbols, native_symbols)
            kind = 'kernel'
        if not (0 <= site + slide < 1 << 64 and 0 <= replacement < 1 << 64):
            raise ValueError('Rebased address overflow')
        bindings.append(
            {
                'kind': kind,
                'module': source[2],
                'old_site': site,
                'new_site': site + slide,
                'old_target': target,
                'new_target': replacement,
            }
        )

    return {
        'native_sha256': hashlib.sha256(native_data).hexdigest(),
        'original_sha256': hashlib.sha256(original_data).hexdigest(),
        'roots': include_roots,
        'excluded_roots': sorted(excluded),
        'components': sorted(selected - codeless),
        'codeless_components': sorted(codeless),
        'kernel_interfaces': sorted(interfaces),
        'slide': slide,
        'bindings': bindings,
        'excluded_metaclass_bindings': excluded_bindings,
        'summary': {
            'total': len(bindings),
            'kernel': sum(b['kind'] == 'kernel' for b in bindings),
            'component': sum(b['kind'] == 'component' for b in bindings),
            'excluded_metaclass': len(excluded_bindings),
        },
        'runtime_qualified': False,
        'loadable': False,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', required=True, type=Path)
    parser.add_argument('--prelinked', required=True, type=Path)
    parser.add_argument('--root', required=True, action='append')
    parser.add_argument('--slide', required=True, type=lambda value: int(value, 0))
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--early-security-init', action='append', default=[], metavar='BUNDLE=ORIGINAL_VA')
    args = parser.parse_args()

    if args.output.exists():
        raise SystemExit('Refuse to overwrite an existing candidate')
    initializers: dict[str, int] = {}
    for request in args.early_security_init:
        identifier, separator, address = request.partition('=')
        if not separator or not identifier or identifier in initializers:
            parser.error('Use one BUNDLE=ORIGINAL_VA initializer per module')
        initializers[identifier] = int(address, 0)

    excluded = {r[1:] for r in args.root if r.startswith('!')}
    include_roots = {r for r in args.root if not r.startswith('!')}
    dropped_personalities: list[str] = []

    orig_to_xml = ep.to_xml

    def filtered_to_xml(value):
        if isinstance(value, dict) and '_PrelinkInfoDictionary' in value:
            for entry in value['_PrelinkInfoDictionary']:
                ident = entry.get('CFBundleIdentifier', '')
                libs = entry.get('OSBundleLibraries')
                if isinstance(libs, dict):
                    for ex in excluded:
                        libs.pop(ex, None)
                if ident and ident not in include_roots and entry.pop('IOKitPersonalities', None):
                    dropped_personalities.append(ident)
        return orig_to_xml(value)

    ep.plan = plan_with_exclusions
    ep.to_xml = filtered_to_xml

    native_data, original_data = args.kernel.read_bytes(), args.prelinked.read_bytes()
    image, report = ep.emit(native_data, original_data, args.root, args.slide, initializers)
    report['dropped_dependency_personalities'] = sorted(dropped_personalities)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(image)
    args.output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(
        f"j716f prelink: {len(image)} bytes, {len(report['components'])} kexts, "
        f"excluded={report['excluded_roots']}, got_rebinds={len(report['excluded_metaclass_bindings'])}, "
        f"dropped_pers={dropped_personalities}"
    )


if __name__ == '__main__':
    main()
