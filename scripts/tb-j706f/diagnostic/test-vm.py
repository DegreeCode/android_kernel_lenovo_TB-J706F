#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the actual arm64 payload and its persistent RAM in an isolated VM."""
import argparse
import gzip
import json
import os
from pathlib import Path
import socket
import struct
import subprocess as sp
import tempfile
import time

from row_image import unwrap

parser = argparse.ArgumentParser()
parser.add_argument('kernel', type=Path, help='ROW diagnostic Image-row.gz')
parser.add_argument('initramfs', type=Path, help='external cpio in boot.img')
parser.add_argument('work', type=Path)
args = parser.parse_args()
work = args.work.resolve()
work.mkdir(exist_ok=True, parents=True)
kernel = args.kernel.resolve()
cpio = args.initramfs.resolve()
required = ['START', 'CONSOLE-PASS', 'PID1-ARM64-RAM', 'TIMER-PASS', 'PASS-RESTART']
markers = [('J706F-DIAG-v2 ' + s).encode() for s in required]
base = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'max',
        '-accel', 'tcg', '-m', '128M', '-smp', '1', '-nodefaults',
        '-no-user-config', '-display', 'none', '-nic', 'none']


def check(ok, message):
    if not ok:
        raise ValueError(message)


def run(mode, extra):
    # No disks. Capture the QEMU RAM buffer after a guest-initiated reset.
    log = work / (mode + '.log')
    ram = work / (mode + '.ram')
    ram.unlink(missing_ok=True)
    cmd = base + ['-kernel', str(kernel), '-serial', 'stdio',
                  '-no-reboot', '-no-shutdown', '-qmp', 'unix:qmp,server=on,wait=off'] + extra
    with tempfile.TemporaryDirectory(dir=work) as tmp, log.open('wb') as out:
        proc = sp.Popen(cmd, stdout=out, stderr=sp.STDOUT, cwd=tmp)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(20)
                limit = time.monotonic() + 30
                for _ in range(500):
                    try:
                        sock.connect(str(Path(tmp)/'qmp'))
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        check(proc.poll() is None, 'QEMU exited during startup')
                        time.sleep(0.01)
                channel = sock.makefile('rwb', buffering=0)
                events = []

                def read():
                    check(time.monotonic() < limit, 'VM deadline exceeded')
                    r = json.loads(channel.readline())
                    if 'event' in r:
                        events.append(r)
                    check('error' not in r, r)
                    return r

                def call(name, **params):
                    channel.write(json.dumps(dict(execute=name, arguments=params)).encode() + b'\n')
                    while 'return' not in (r := read()):
                        pass
                    return r['return']

                check('QMP' in read(), 'QMP not ready')
                call('qmp_capabilities')
                while not any(r.get('event') == 'STOP' for r in events):
                    read()
                check(any(r.get('event') == 'SHUTDOWN' and r.get('data', {}).get('guest')
                          and r['data']['reason'] == 'guest-reset' for r in events), events)
                call('pmemsave', val=0x46000000, size=0x40000, filename=str(ram))
                call('quit')
                channel.close()
                check(proc.wait(timeout=5) == 0, 'QEMU exit status')
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    text = log.read_bytes()
    data = ram.read_bytes()
    if mode == 'reject':
        check(not any(m in text or m in data for m in markers), 'unexpected startup')
        print('PASS rejected changed memory layout before PID 1')
        return
    check(len(data) == 0x40000, 'unexpected ramoops size')
    sig, cursor, count = struct.unpack_from('<III', data)
    check(sig == 0x43474244 and 0 < count == cursor < len(data)-12, 'ramoops header')
    for buf in [text, data[12:12+count]]:
        check(all(buf.count(m) == 1 for m in markers), 'missing/duplicate marker in ' + mode)
        check([buf.index(m) for m in markers] == sorted(buf.index(m) for m in markers), 'order')
        for token in (b'Kernel panic', b'WARNING: CPU:', b'BUG:', b'J706F-DIAG-v2 FAIL',
                      b'Kernel image misaligned', b'failed to set PC mode',
                      b'Unable to detect cache hierarchy', b'unable to open an initial console',
                      b'DEADLINE', b'RESET-FAILED', b'UNTRUSTED', b'/dev/vda', b'VFS: Mounted root'):
            check(token not in buf, 'unexpected ' + repr(token))
    check(b'J706F-DIAG-v2 IMAGE-MOD-2M=0x0\r\n' in text or
          b'J706F-DIAG-v2 IMAGE-MOD-2M=0x0\n' in text, 'physical kernel alignment')
    check(b'J706F-DIAG-v2 CACHE levels=2 leaves=3 mapped=1' in text, 'virt cache map')
    check(b'RAM diagnostic preserving firmware suspend mode' in text, 'PSCI mode policy')
    check(b'Run /init as init process' in text and b'reboot: Restarting system' in text,
          'missing init/reboot messages')
    print(f'PASS {mode}: init, timer, normal restart and console RAM ({count} bytes)')


image = unwrap(gzip.decompress(kernel.read_bytes()))
check(image.count(cpio.read_bytes()) == 1, 'internal and external initramfs mismatch')
sp.run(base + ['-machine', 'dumpdtb=virt.dtb'], cwd=work, check=True, stderr=sp.DEVNULL)
run('normal', ['-initrd', str(cpio)])
(work/'bad.cpio').write_bytes(b'UNTRUSTED ramdisk')
run('override', ['-initrd', str(work/'bad.cpio'), '-append',
                 'init=/UNTRUSTED rdinit=/UNTRUSTED root=/dev/vda panic=0'])
# The 128 MiB fixture is required. A different RAM size must be refused.
run('reject', ['-m', '160M'])
