#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Use fixed ROW profiles in the RAM guest. No files from a live camera."""
from hashlib import sha256
from pathlib import Path
import sys

base = Path(sys.argv[1]).resolve(strict=True)
root = Path('qcom/sm7150/lenovo/tb-j706f/camera')
expected = {
    'ov13b10.bin': 'be1ba9d2865f427f550fb5d5895ee04da4e90d88382e6fbf3b16a989d348be7f',
    'gc5035.bin': 'adb828a2d1722ac8a66ad044bfebe8de346ffa9ad9530ecca3aac591c99e45ad',
    's5k4h7.bin': '13493087e058ec95c129f272aadea6593e76afc8cab4dbade8b45458a58174f5',
}
with open('firmware-spec', 'x') as spec:
    path = Path('/')
    for component in ('lib', 'firmware', *root.parts):
        path = path/component
        print('dir', path, '0755 0 0', file=spec)
    for name, digest in expected.items():
        source = base/'firmware'/root/name
        if (source.resolve(strict=True) != source or not source.is_file()
                or any(c.isspace() for c in str(source))
                or sha256(source.read_bytes()).hexdigest() != digest):
            raise ValueError('invalid camera profile')
        print('file', path/name, source, '0400 0 0', file=spec)
