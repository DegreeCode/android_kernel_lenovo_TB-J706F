#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build temporary HID fixtures, optionally from the two known report descriptors."""
from hashlib import sha256
from pathlib import Path
import sys

# A minimal boot keyboard with consumer keys and a six-byte status payload.
keyboard = bytes.fromhex('''
05 01 09 06 a1 01 85 03 05 07 19 e0 29 e7 15 00 25 01
75 01 95 08 81 02 75 08 95 01 81 01 19 00 29 65 15 00
25 65 95 06 81 00 c0
05 0c 09 01 a1 01 85 05 15 00 26 ff 03 19 00 2a ff 03
75 10 95 01 81 00 c0
06 a0 ff 09 01 a1 01 85 06 09 01 15 00 26 ff 00 75 08
95 06 81 02 c0''')
# Standalone fixture for the pointing interface, without vendor settings.
touchpad = bytes.fromhex('''
05 01 09 02 a1 01 85 01 09 01 a1 00 05 09 19 01 29 03
15 00 25 01 75 01 95 03 81 02 75 05 95 01 81 01 05 01
09 30 09 31 15 81 25 7F 75 08 95 02 81 06 c0 c0''')
pairs = [
    ('keyboard', keyboard, '772fe8598658618b7085c007fb3087f11006073c937333f77747df5259cbf72d'),
    ('touchpad', touchpad, '74551a807a5b582e2e4a495ffb12bd4c412c82f9f3f74e7a40ca9448a4c87bd1'),
]
for name, desc, want in pairs:
    if sys.argv[1]:
        root = Path(sys.argv[1]).resolve(strict=True)
        path = root / (name + '.rdesc')
        if path.is_symlink() or not path.is_file() or path.stat().st_size > 1024:
            raise ValueError('unexpected report descriptor file')
        desc = path.read_bytes()
        if sha256(desc).hexdigest() != want:
            raise ValueError('wrong report descriptor')
    print('static const u8 ' + name + '_desc[] = {' + ','.join(map(str, desc)) + '};')
print('#define INSTALLED_DESCRIPTORS ' + ('1' if sys.argv[1] else '0'))
