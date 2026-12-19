#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Construct disposable QEMU fixtures from S630601 radio firmware."""
from hashlib import sha256
from pathlib import Path
import struct
import sys


def checked(name, expected):
    path = root / name
    if path.is_symlink() or path.resolve() != path:
        raise ValueError('unexpected link in the radio staging directory')
    data = path.read_bytes()
    if sha256(data).hexdigest() != expected:
        raise ValueError(f'wrong S630601 firmware: {name}')
    Path(name).write_bytes(data)
    spec.write(f'file /lib/firmware/qca/{name} {name} 0400 0 0\n')
    return data


def digest(data):
    return '{' + ','.join(str(x) for x in sha256(data).digest()) + '}'


def nvm_payload(raw):
    # Change only the copy used by this independent transport calculation.
    data = bytearray(raw)
    outer, inner = struct.unpack_from('<II', data)
    if outer & 255 != 4 or inner & 255 != 2 or (outer >> 8) != len(data) - 4:
        raise ValueError('wrong NVM envelope')
    pos, end = 8, 8 + (inner >> 8)
    seen = []
    while pos + 12 <= end:
        tag, length = struct.unpack_from('<HH', data, pos)
        pos += 12
        if pos + length > end:
            raise ValueError('short NVM entry')
        if tag == 17 and length >= 3:
            data[pos] |= 0x80
            data[pos + 2] = 14  # WCN3990 at 3 Mbaud
            seen.append(tag)
        if tag == 27 and length:
            data[pos] |= 1
            seen.append(tag)
        pos += length
    if pos != end or sorted(seen) != [17, 27]:
        raise ValueError('unexpected HCI or sleep bits')
    return data


files = (
    ('11', 'd6532b99875890fb7969874ff6e904939ca0d6f2d2bd1e1fd3ae86470bebc9f5',
     '206deb651dcfd187d1fd39f1f064af20324d1b4e28dcd72f5ed23bb8ef605d00'),
    ('20', 'd9afa5d9facd528f437e83bcc8147681afd432296ebbba5e77904c13fab28209',
     '6c96fe067860a79813b466a1d4644dc2748a4191b21a986a44d2cc0fe6ccaca7'),
    ('21', 'd0b8b96cdf317800420fcb8bf7b7e60c10ef7c42f4a5013984c2edc70b7d7c57',
     'ab06ae3513c5407ad12307433837e34a457f9608a1e6babc541847246e1a9f14'),
)
root = Path(sys.argv[1]).resolve(strict=True)
with open('qca-spec', 'x') as spec, open('qca-data.h', 'x') as out:
    spec.write('dir /lib/firmware/qca 0755 0 0\n')
    for suffix, phash, nhash in files:
        patch = checked('crbtfw' + suffix + '.tlv', phash)
        nvm = nvm_payload(checked('crnv' + suffix + '.bin', nhash))
        rom, = struct.unpack_from('<H', patch, 18)
        mode = patch[14]
        if rom not in (0x101, 0x200, 0x201) or mode not in (0, 3):
            raise ValueError('unknown WCN3990 version or acknowledgment mode')
        counts = [(len(x) + 242) // 243 for x in (patch, nvm)]
        out.write(f'{{ {rom}, {mode}, {{ {len(patch)}, {len(nvm)} }}, '
                  f'{sum(counts)}, {{ {digest(patch)}, {digest(nvm)} }} }},\n')
        print(f'WCN3990 ROM {suffix}, patch and NVM segments {counts}')
