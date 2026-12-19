#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check each ARM64 module import against the same build's exported symbol CRC."""
import argparse
from graphlib import TopologicalSorter
from pathlib import Path
import re
import struct
import subprocess
import tempfile

SH = struct.Struct('<IIQQQQIIQQ')
SYM = struct.Struct('<IBBHQQ')
BASIC = struct.Struct('<Q56s')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def string(table, start):
    require(0 <= start < len(table), 'invalid string offset')
    return table[start:table.index(b'\0', start)].decode('ascii')


def parts(data):
    require(data[:6] == b'\x7fELF\x02\x01' and len(data) >= 64 and
            struct.unpack_from('<HH', data, 16) == (1, 183), 'expected ARM64 ELF64 ET_REL')
    pos, = struct.unpack_from('<Q', data, 40)
    size, count, strings = struct.unpack_from('<HHH', data, 58)
    require(size == SH.size and strings < count and pos + count * size <= len(data),
            'section table bounds')
    sections = list(SH.iter_unpack(data[pos:pos + count * size]))

    def payload(entry):
        offset, length = entry[4:6]
        require(entry[1] != 8 and offset + length <= len(data), 'section bounds')
        return data[offset:offset + length]

    names = payload(sections[strings])
    needed = {'.symtab', '.modinfo', '__versions'}
    selected = {}
    for entry in sections:
        name = string(names, entry[0])
        if name in needed:
            require(name not in selected, f'duplicate {name}')
            selected[name] = entry
    require(needed == selected.keys(), 'missing module metadata or basic CRC table')
    table = selected['.symtab']
    require(table[1] == 2 and table[6] < count and table[9] == SYM.size and
            table[5] % SYM.size == 0, 'bad symbol table')
    names = payload(sections[table[6]])
    imports, weak = set(), set()
    for index, info, _, shndx, _, _ in SYM.iter_unpack(payload(table)):
        if not shndx and info >> 4 in (1, 2):
            (imports if info >> 4 == 1 else weak).add(string(names, index))
    meta = payload(selected['.modinfo']).split(b'\0')
    return imports, weak, meta, payload(selected['__versions'])


def module(data, stem, release, exports):
    imports, weak, meta, versions = parts(data)

    def value(key):
        matches = [item.split(b'=', 1)[1].decode('ascii')
                   for item in meta if item.startswith(key.encode() + b'=')]
        require(len(matches) == 1, f'{stem}: missing or duplicate {key}')
        return matches[0]

    require(value('name') == stem.replace('-', '_') and value('intree') == 'Y',
            f'{stem}: wrong module identity')
    magic = value('vermagic').split()
    require(magic[0] == release and {'modversions', 'aarch64'} <= set(magic),
            f'{stem}: wrong kernel release or architecture')
    require(versions and len(versions) % BASIC.size == 0, f'{stem}: bad __versions length')
    needs = set()
    seen = set()
    for crc, padded in BASIC.iter_unpack(versions):
        key = string(padded, 0)
        require(key not in seen and key in exports, f'{stem}: duplicate or unexported {key}')
        expected, owner = exports[key]
        require(crc == expected, f'{stem}: version mismatch for {key}')
        seen.add(key)
        if owner != 'vmlinux':
            needs.add(Path(owner).name)
    imports.add('module_layout')
    imports.update(weak & exports.keys())
    require(seen == imports, f'{stem}: missing or extra versions {sorted(seen ^ imports)[:8]}')
    depends = [item for item in value('depends').split(',') if item]
    require(sorted(needs) == sorted(depends), f'{stem}: dependencies differ')
    return seen, needs


def check(out):
    release = (out / 'include/config/kernel.release').read_text().strip()
    entries = (out / 'modules.order').read_text().splitlines()
    require(entries and len(entries) == len(set(entries)), 'empty or duplicate module list')
    owners = {'vmlinux'}
    for entry in entries:
        require(re.fullmatch(r'[A-Za-z0-9._/+\-]+\.o', entry) and not Path(entry).is_absolute()
                and '..' not in Path(entry).parts, 'invalid module path')
        owners.add(entry[:-2])
    exports = {}
    for line in (out / 'Module.symvers').read_text().splitlines():
        crc, key, owner, kind, _ = line.split('\t')
        require(key not in exports and owner in owners and re.fullmatch(r'0x[\da-f]{8}', crc)
                and kind.startswith('EXPORT_SYMBOL'), f'bad export {key}')
        exports[key] = (int(crc, 16), owner)
    graph = {}
    total = 0
    unique = set()
    for entry in entries:
        p = Path(entry).with_suffix('.ko')
        require(p.stem not in graph, f'duplicate name {p.stem}')
        imported, graph[p.stem] = module((out / p).read_bytes(), p.stem, release, exports)
        unique.update(imported)
        total += len(imported)
    order = list(TopologicalSorter(graph).static_order())
    require(len(order) == len(entries), 'missing provider in module graph')
    print(f'PASS {len(order)} ARM64 modules, {total} import CRCs, {len(unique)} symbols, '
          f'{sum(map(len, graph.values()))} dependencies')
    return exports


# Every CRC is checked on the build output. Verify installed files by comparing
# the exact post-strip bytes before checking the detached kernel CMS signature.
TRAILER = b'~Module signature appended~\n'


def split_module(data):
    start = len(data) - len(TRAILER) - 12
    require(start > 0 and data.endswith(TRAILER), 'unsigned module')
    require(data[start:start+8] == b'\0\0\2\0\0\0\0\0', 'unsupported signature header')
    length, = struct.unpack_from('>I', data, start+8)
    require(0 < length < start, 'bad signature length')
    return data[:start-length], data[start-length:start]


def verify_signature(body, cms, work, positive=True):
    signed = work / 'module.der'
    content = work / 'content.ko'
    trust = work / 'signer.pem'
    signed.write_bytes(cms)
    content.write_bytes(body)
    # Never consult the system certificate store or signer-supplied certs.
    verify = ['openssl', 'cms', '-verify', '-inform', 'DER', '-binary', '-in', signed,
              '-content', content, '-nointern', '-certfile', trust, '-CAfile', trust,
              '-no-CApath', '-no-CAstore', '-purpose', 'any']
    result = subprocess.run(verify, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    if positive:
        require(result.returncode == 0, 'module signature failed')
        details = subprocess.check_output(['openssl', 'cms', '-cmsout', '-print',
                                           '-inform', 'DER', '-in', signed])
        require(details.count(b'algorithm: sha512 (2.16.840.1.101.3.4.2.3)') == 2,
                'expected one SHA-512 digest and one SHA-512 signer')
    else:
        require(result.returncode != 0, 'corrupt module accepted')


def installed(out, directory):
    require(directory.name == (out / 'include/config/kernel.release').read_text().strip(),
            'bad installation directory')
    require(not any(f.is_symlink() for f in directory.rglob('*')), 'module link detected')
    entries = (out / 'modules.order').read_text().splitlines()
    expected = {Path(entry).with_suffix('.ko') for entry in entries}
    staged = {f.relative_to(directory) for f in directory.rglob('*.ko')}
    require(staged == {Path('kernel') / p for p in expected}, 'incorrect installed module list')
    cert = out / 'certs/signing_key.x509'
    with tempfile.TemporaryDirectory(dir=out) as temp:
        work = Path(temp)
        subprocess.run(['openssl', 'x509', '-inform', 'DER', '-in', cert,
                        '-out', work / 'signer.pem'], check=True)
        copy = work / 'stripped.ko'
        for idx, module_path in enumerate(sorted(expected)):
            data = (directory / 'kernel' / module_path).read_bytes()
            body, cms = split_module(data)
            subprocess.run(['llvm-strip', '--strip-debug', '-o', copy, out / module_path],
                           check=True)
            require(copy.read_bytes() == body, f'changed installed module {module_path}')
            verify_signature(body, cms, work)
            if idx == 0:
                verify_signature(body[:-1] + bytes([body[-1] ^ 1]), cms, work, False)
                verify_signature(body, cms[:-1] + bytes([cms[-1] ^ 1]), work, False)
    print(f'PASS {len(expected)} exact stripped modules, CMS/SHA-512 and two corrupt inputs')


def negatives(out, exports):
    entry = Path((out / 'modules.order').read_text().splitlines()[0]).with_suffix('.ko')
    original = (out / entry).read_bytes()
    _, _, _, crc_table = parts(original)
    release = (out / 'include/config/kernel.release').read_text().strip()
    require(original.count(crc_table) == 1, 'ambiguous version table')
    first = original.index(crc_table)
    variants = [
        (original[:63], release),
        (original[:18] + b'\x3e\0' + original[20:], release),
        (original, release + '-wrong'),
        (original[:first] + bytes([original[first] ^ 1]) + original[first+1:], release),
        (original[:first+8] + b'\0' + original[first+9:], release),
        (original, release.split('-')[0]),
    ]
    for blob, version in variants:
        try:
            module(blob, entry.stem, version, exports)
        except ValueError:
            continue
        raise ValueError('wrong module ABI was accepted')
    print(f'PASS {len(variants)} invalid ABI combinations rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--installed', type=Path, help='lib/modules/<release> with signed .ko files')
    args = parser.parse_args()
    exports = check(args.out)
    negatives(args.out, exports)
    if args.installed:
        installed(args.out, args.installed)
