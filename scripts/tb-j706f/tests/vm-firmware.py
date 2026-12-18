#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build ephemeral, local-only input for the firmware loader guest."""
from hashlib import sha256
import json
from pathlib import Path
import re
import struct
import sys

base = Path(sys.argv[1]).resolve(strict=True)
tree = base/'firmware'
inventory = json.loads((base/'inventory.json').read_text())['checks']
firmware = {}
paths = set()
board = 'qcom/sm7150/lenovo/tb-j706f'
prefixes = ('adsp', 'cdsp', 'modem', 'a615_zap', 'venus')
patterns = (
    board + r'/(adsp|cdsp|modem|a615_zap|venus)\.(mdt|b[0-9][0-9])',
    r'qcom/(a630_sqe\.fw|a618_gmu\.bin)',
    r'qca/(crbtfw(11|20|21)\.tlv|crnv(11|20|21)\.bin)',
    r'ath10k/WCN3990/hw1\.0/board\.bin',
)


def require(ok, why):
    if not ok:
        raise ValueError(why)


def array(digest):
    return '{' + ','.join(map(str, digest)) + '}'


def image(stem, blob):
    # Model the expected memory independently from the kernel's loader.
    off, = struct.unpack_from('<I', blob, 28)
    size, count = struct.unpack_from('<HH', blob, 42)
    require(blob[:7] == b'\x7fELF\x01\x01\x01' and size == 32 and 2 < count <= 100,
            'invalid ELF header')
    loads = []
    for n in range(count):
        kind, _, _, addr, length, memory, flags, _ = struct.unpack_from('<8I', blob, off+n*size)
        if kind != 1 or not memory or (flags >> 24) & 7 == 2:
            continue
        data = firmware[f'{board}/{stem}.b{n:02}'] if length else b''
        require(len(data) == length <= memory, 'invalid loadable segment')
        loads.append((addr, addr + memory, data))
    loads.sort()
    require(loads and all(a[1] <= b[0] for a, b in zip(loads, loads[1:])), 'segment overlap')
    low = loads[0][0]
    span = ((loads[-1][1] + 4095) & ~4095) - low
    require(0 < span <= 128*1024*1024, 'invalid allocation')
    raw = bytearray(span)
    for addr, _, data in loads:
        raw[addr-low:addr-low+len(data)] = data
    return span, low, array(sha256(raw).digest())


require(len(inventory) == 84 and ' ' not in str(base), 'unexpected fixture set')
for name, meta in sorted(inventory.items()):
    require(any(re.fullmatch(pattern, name) for pattern in patterns), 'unexpected firmware name')
    file = tree/name
    require(file.resolve(strict=True) == file and file.is_file(), 'unexpected link')
    raw = file.read_bytes()
    require(len(raw) == meta['bytes'] and sha256(raw).hexdigest() == meta['sha256'],
            'different firmware content')
    firmware[name] = raw
    path = Path('/lib/firmware')/name
    paths.update(p for p in path.parents if p != Path('/'))
with open('firmware-spec', 'x') as spec, open('firmware-tests.h', 'x') as header:
    for path in sorted(paths, key=lambda p: (len(p.parts), str(p))):
        print('dir', path, '0755 0 0', file=spec)
    for name, content in firmware.items():
        print('file', '/lib/firmware/' + name, tree/name, '0400 0 0', file=spec)
        fields = [f'"{name}"', str(len(content)), array(sha256(content).digest())]
        if name.endswith('.mdt'):
            stem = Path(name).stem
            require(stem in prefixes, 'unknown split image')
            fields.extend(map(str, image(stem, content)))
        else:
            fields.extend(['0', '0', '{0}'])
        print('{' + ', '.join(fields) + '},', file=header)
