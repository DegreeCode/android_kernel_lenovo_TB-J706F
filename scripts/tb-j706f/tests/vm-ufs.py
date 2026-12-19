#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the ordinary QEMU virt command with two anonymous in-memory UFS LUs."""
import fcntl
import os
from pathlib import Path
import subprocess
import sys

mode, directory, *args = sys.argv[1:]
if mode not in ('ufs', 'mcq') or args[0] != 'qemu-system-aarch64':
    raise ValueError('unsupported UFS test')
if args[1:17] != ['-M', 'virt,gic-version=3', '-accel', 'tcg', '-cpu', 'max',
                   '-m', '1536M', '-smp', '2', '-nodefaults', '-no-user-config',
                   '-display', 'none', '-nic', 'none']:
    raise ValueError('unexpected machine or devices')
if (len(args) != 28 or args[17:20] != ['-no-reboot', '-serial', 'stdio'] or
        args[20::2] != ['-dtb', '-kernel', '-initrd', '-append'] or
        not all(Path(args[i]).is_file() for i in (21, 23, 25))):
    raise ValueError('unexpected boot files or extra device options')

# No host block path, image file, shared directory or network interface is used.
size = 32 * 1024 * 1024
fds = []
args += ['-device', 'ufs,id=ufs0,addr=1,serial=0001,mcq=' + ('on' if mode == 'mcq' else 'off')]
for lun in (0, 1):
    fd = os.memfd_create(f'j706f-vm-{lun}', os.MFD_ALLOW_SEALING)
    os.ftruncate(fd, size)
    fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL)
    fds.append(fd)
    args += ['-drive', f'file=/proc/self/fd/{fd},if=none,format=raw,id=ram{lun}',
             '-device', f'ufs-lu,bus=ufs0,lun={lun},drive=ram{lun}']

subprocess.run(args, pass_fds=tuple(fds), check=True)
data = Path(directory, 'logical.img').read_bytes()
cipher = Path(directory, 'xts.img').read_bytes()
if len(data) != 259 * 4096 or len(cipher) != 4 * 4096:
    raise ValueError('unexpected image size')
for index, fd in enumerate(fds):
    expected = bytearray(size)
    if index == 0:
        first = 128 * 4096
        expected[1024 * 4096:1152 * 4096] = data[:first]
        expected[256 * 4096:(256 + 131) * 4096] = data[first:]
        # The final negative fixture flips the first byte of hash block 258.
        expected[(256 + 130) * 4096] ^= 1
    else:
        expected[8192:16384] = cipher[8192:]
    if os.pread(fd, size, 0) != expected:
        raise ValueError(f'backing bytes differ in virtual LU{index}')
    os.close(fd)
print('PASS UFS guest writes verified in two anonymous RAM files')
