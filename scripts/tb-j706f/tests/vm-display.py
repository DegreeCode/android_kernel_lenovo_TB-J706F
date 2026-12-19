#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the synthetic scanout only in an anonymous virt guest RAM image."""
import fcntl
import os
from pathlib import Path
import struct
import subprocess
import sys

args = sys.argv[1:]
if not args or args[0] != 'qemu-system-aarch64':
    raise ValueError('unexpected emulator')
if args[1:17] != ['-M', 'virt,gic-version=3', '-accel', 'tcg', '-cpu', 'max',
                   '-m', '1536M', '-smp', '2', '-nodefaults', '-no-user-config',
                   '-display', 'none', '-nic', 'none']:
    raise ValueError('unexpected machine or devices')
if (len(args) != 28 or args[17:20] != ['-no-reboot', '-serial', 'stdio'] or
        args[20::2] != ['-dtb', '-kernel', '-initrd', '-append'] or
        not all(Path(args[i]).is_file() for i in (21, 23, 25))):
    raise ValueError('unexpected boot files or extra device options')

ram = 1536 << 20
width, height = 2560, 1600
offset = 0x9c000000 - 0x40000000
length = width * height * 4
end = offset + (24 << 20)
pad = b'\xa5' * (end - offset - length)
fd = os.memfd_create('j706f-display-virt', os.MFD_ALLOW_SEALING)
os.ftruncate(fd, ram)
fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL)
os.pwrite(fd, pad, offset + length)
args[2] += ',memory-backend=vmram'
args += ['-object', f'memory-backend-file,id=vmram,size={ram},share=on,mem-path=/proc/self/fd/{fd}']


def frame(n):
    # Eight solid bars with a row gradient. All channels and all four edges vary.
    actual = os.pread(fd, length, offset)
    for y in range(height):
        row = b''.join(struct.pack('<BBBB', (i * 37 + n * 53) & 255, (y + n) & 255,
                                   (y // 8 + i * 23 + n * 17) & 255, 255) * (width // 8)
                       for i in range(8))
        if row != actual[4*y*width:4*(y+1)*width]:
            raise RuntimeError(f'frame {n} differs at row {y}')
    if os.pread(fd, len(pad), offset + length) != pad:
        raise RuntimeError('framebuffer padding or DFPS canary changed')


seen = []
with subprocess.Popen(args, pass_fds=(fd,), stdin=subprocess.PIPE,
                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
    try:
        for line in vm.stdout:
            sys.stdout.buffer.write(line)
            sys.stdout.buffer.flush()
            if line.strip() in (b'J706F FRAME 1', b'J706F FRAME 2'):
                n = int(line.split()[2])
                frame(n)
                seen.append(n)
                vm.stdin.write(b'y\n')
                vm.stdin.flush()
        if vm.wait() or seen != [1, 2, 1]:
            raise RuntimeError(f'expected A/B/A, saw {seen}')
    finally:
        if vm.poll() is None:
            vm.kill()
os.close(fd)
print('J706F DISPLAY PASS 3 full 2560x1600 frames, untouched padding and DFPS')
