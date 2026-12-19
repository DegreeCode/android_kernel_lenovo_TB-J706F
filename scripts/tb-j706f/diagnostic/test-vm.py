#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the actual arm64 payload and its persistent RAM in an isolated VM."""
import argparse
import gzip
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess as sp
import tempfile
import time

from row_image import TAGS, image_tag, unwrap, wrap

parser = argparse.ArgumentParser()
parser.add_argument('kernel', type=Path, help='ROW diagnostic Image-row.gz')
parser.add_argument('initramfs', type=Path, help='external cpio in boot.img')
parser.add_argument('work', type=Path)
args = parser.parse_args()
work = args.work.resolve()
work.mkdir(exist_ok=True, parents=True)
kernel = args.kernel.resolve()
cpio = args.initramfs.resolve()
image = unwrap(gzip.decompress(kernel.read_bytes()))
tag = image_tag(image)
kms = tag == TAGS['kms']
splash = kms or tag == TAGS['splash']
mdp = splash or tag == TAGS['mdp']
handoff = mdp or tag == TAGS['handoff']
smmu = handoff or tag == TAGS['smmu']
icc = smmu or tag == TAGS['icc']
pins = icc or tag == TAGS['pins']
power = pins or tag == TAGS['power']
screen = tag == TAGS['screen']
ack = tag == TAGS['ack']
smp = power or screen or ack or tag == TAGS['smp']
required = ['START', 'CONSOLE-PASS', 'PID1-ARM64-RAM', 'TIMER-PASS', 'PASS-RESTART']
if smp:
    required[:0] = ['SMP online=8 mapped=8']
    required.insert(-2, 'CPU-TIMERS-8-PASS')
if ack:
    required[-2:-2] = ['BINDER8-PASS', 'BPF-MAP-PASS', 'MEMFD-PASS']
if screen:
    required[-2:-2] = ['WAIT-KMS', 'VIRTUAL-OUTPUT', 'MODESET-PASS',
                       'VIRTUAL-KMS-PASS', 'BLANK-PASS']
if power:
    required[:0] = ['WATCH-BEGIN']
    required.insert(2, 'VIRTUAL providers=0')
markers = [tag + s.encode() for s in required]
base = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'max',
        '-accel', 'tcg', '-m', '512M' if ack or screen or power else '128M', '-smp', '8' if smp else '1', '-nodefaults',
        '-no-user-config', '-display', 'none', '-nic', 'none']


def check(ok, message):
    if not ok:
        raise ValueError(message)


def check_kms(buf):
    # Compare complete lines so extra writes, errors or duplicate samples fail.
    phases = [
        b'SPLASH ADOPTED', b'MDP LINKED', b'KMS ROUTE ctl=0 mixers=1', b'KMS REGISTERED',
        b'START', b'CPU-TIMERS-8-PASS', b'KMS OPEN', b'KMS MODE-OK', b'KMS BUFFER-OK',
        b'KMS PATTERN-OK',
        b'KMS DSI link=0 w=1280 h=1600 wc=3841 fmt=8 mode=5 dsc=0 dt=57 under=0',
        b'KMS DSI link=1 w=1280 h=1600 wc=3841 fmt=8 mode=5 dsc=0 dt=57 under=0',
        b'KMS GBR-ROWS', b'KMS MIXER index=0 width=2560 height=1600', b'KMS SNAPSHOT-OK',
        b'KMS WAIT restore=0 samples=3 first=3 seen=3 last=0',
        b'KMS PREPARE restore=0', b'KMS TX restore=0 busy=3 fresh=0 idle=1 under=0',
        b'KMS COMMIT-OK', b'KMS SHOW',
        b'KMS WAIT restore=1 samples=3 first=3 seen=3 last=0',
        b'KMS PREPARE restore=1', b'KMS TX restore=1 busy=3 fresh=0 idle=1 under=0',
        b'KMS RESTORED', b'KMS USER-PASS', b'TIMER-PASS',
        b'PASS-RESTART', b'KMS UNREGISTERED', b'SPLASH RECHECK', b'SPLASH RELEASED',
    ]
    actual = []
    shown = None
    for line in buf.splitlines():
        prefix, _, event = line.partition(tag)
        if event == b'KMS SHOW' or event.startswith(b'KMS WAIT '):
            stamp = re.search(rb'\[\s*(\d+)\.(\d{6})\]\s*$', prefix)
            check(stamp, 'missing KMS timestamp')
            now = int(stamp[1]) * 1_000_000 + int(stamp[2])
            if event == b'KMS SHOW':
                shown = now
            else:
                event, sep, elapsed = event.rpartition(b' us=')
                check(sep and elapsed.isdigit() and 0 < int(elapsed) < 200_000,
                      'invalid dual DSI idle wait')
                if event.startswith(b'KMS WAIT restore=1 '):
                    check(shown is not None and now - int(elapsed) - shown >= 8_000_000,
                          'restore began before the 8-second hold completed')
        if event.startswith(b'KMS ') or event in phases:
            actual.append(event)
    check(actual == phases, 'unexpected KMS transaction ' + repr(actual))


def run(mode, extra, payload=kernel):
    # No disks. Capture the QEMU RAM buffer after a guest-initiated reset.
    log = work / (mode + '.log')
    ram = work / (mode + '.ram')
    ram.unlink(missing_ok=True)
    cmd = base + ['-kernel', str(payload), '-serial', 'stdio',
                  '-no-reboot', '-no-shutdown', '-qmp', 'unix:qmp,server=on,wait=off'] + extra
    with tempfile.TemporaryDirectory(dir=work) as tmp, log.open('wb') as out:
        start_time = time.monotonic()
        proc = sp.Popen(cmd, stdout=out, stderr=sp.STDOUT, cwd=tmp)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(140 if screen else 65 if ack or power else 35)
                limit = time.monotonic() + (150 if screen else 75 if ack or power else 45)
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
    if mode.startswith('reject-'):
        check(not any(m in text or m in data for m in markers), 'unexpected startup')
        check(not text and not any(data), 'unexpected output on rejection')
        print(f'PASS {mode} reset before PID 1')
        return
    check(len(data) == 0x40000, 'unexpected ramoops size')
    sig, cursor, count = struct.unpack_from('<III', data)
    check(sig == 0x43474244 and 0 < count == cursor < len(data)-12, 'ramoops header')
    if mode == 'deadline':
        # In interrupt context the asynchronous UART can still have pending
        # bytes when PSCI resets the CPUs. The tablet only has the RAM log.
        check(time.monotonic() - start_time >= (88 if screen else 24 if power else 19 if ack else 9.5),
              'emergency restart occurred too soon')
        check(data[12:12+count].count(tag + b'DEADLINE') == 1, 'missing RAM deadline')
        check(text.count(tag + b'DEADLINE') <= 1, 'duplicate serial deadline')
        for buf in [text, data[12:12+count]]:
            check(b'Run /init as init process' in buf, 'fixture did not start')
            check(tag + b'START' not in buf and tag + b'PASS' not in buf,
                  'normal PID 1 unexpectedly ran')
            check(b'Kernel panic' not in buf and b'BUG:' not in buf, 'fixture panicked')
        print('PASS VM-only stalled PID 1 forced emergency reset')
        return
    for buf in [text, data[12:12+count]]:
        check(all(buf.count(m) == 1 for m in markers), 'missing/duplicate marker in ' + mode)
        check([buf.index(m) for m in markers] == sorted(buf.index(m) for m in markers), 'order')
        for token in (b'Kernel panic', b'WARNING: CPU:', b'BUG:', tag + b'FAIL',
                      b'Kernel image misaligned', b'failed to set PC mode',
                      b'Unable to detect cache hierarchy', b'unable to open an initial console',
                      b'DEADLINE', b'RESET-FAILED', b'UNTRUSTED', b'/dev/vda', b'VFS: Mounted root'):
            check(token not in buf, 'unexpected ' + repr(token))
    check(tag + b'IMAGE-MOD-2M=0x0\r\n' in text or
          tag + b'IMAGE-MOD-2M=0x0\n' in text, 'physical kernel alignment')
    check(tag + b'CACHE levels=2 leaves=3 mapped=1' in text, 'virt cache map')
    check(b'RAM diagnostic preserving firmware suspend mode' in text, 'PSCI mode policy')
    if power:
        profile = b'handoff' if handoff else b'smmu' if smmu else b'icc' if icc else b'pins' if pins else b'power'
        if mdp:
            profile = b'kms' if kms else b'splash' if splash else b'mdp'
        check(b'isolated ' + profile + b' test tree selected' in text and
              b'TB-J706F power control test on QEMU virt' in text and b'/344064K' in text,
              'unexpected power tree or memory')
        if handoff:
            for buf in (text, data[12:12+count]):
                check(buf.count(tag + b'HANDOFF VM-PASS') == 1 and
                      tag + b'HANDOFF VM-FAIL' not in buf and tag + b'HANDOFF READY' not in buf,
                      'SMMU handoff simulation failure')
            print('PASS simulated firmware import, shared bank, lookup and rejection tests')
        if mdp:
            lifecycle = [tag + m for m in (b'MDP MATCH exact', b'MDP HOLD refs=2',
                          b'MDP CLIENT refs=1', b'MDP LINKED', b'PASS-RESTART',
                          b'MDP FIRMWARE refs=1', b'MDP RESTORED')]
            for buf in (text, data[12:12+count]):
                check(all(buf.count(m) == 1 for m in lifecycle), 'incomplete MDP transaction')
                check([buf.index(m) for m in lifecycle] == sorted(buf.index(m) for m in lifecycle),
                      'MDP reference order')
            print('PASS virtual OF IOMMU client, firmware transfer, unbind and restoration')
        if splash:
            phases = [tag + m for m in (b'MDP CLIENT refs=1', b'SPLASH VM-HWCG',
                      b'SPLASH VM-GUARDS',
                      b'SPLASH STATE ACTIVE', b'SPLASH HELD refs=15', b'SPLASH ADOPTED',
                      b'MDP LINKED', b'PASS-RESTART', b'SPLASH RECHECK', b'SPLASH UNCHANGED',
                      b'SPLASH RELEASED', b'MDP FIRMWARE refs=1', b'MDP RESTORED')]
            for buf in (text, data[12:12+count]):
                check(all(buf.count(m) == 1 for m in phases) and tag + b'SPLASH READONLY' not in buf,
                      'splash simulation failure')
                check([buf.index(m) for m in phases] == sorted(buf.index(m) for m in phases),
                      'display references released out of sequence')
            print('PASS virtual splash guards, 15 clock references, adoption and release')
        if kms:
            for buf in (text, data[12:12+count]):
                check_kms(buf)
            print('PASS DRM dual DSI idle waits, 8-second bars, mixer restore and device removal')
        for item in (tag + b'PROBE ', tag + b'PROVIDERS ', tag + b'SPMI ',
                     tag + b'PMIC ', tag + b'TLMM ', tag + b'PMIC-GPIO ',
                     tag + b'SMMU ', tag + b'ICC ', tag + b'MISSING ',
                     b'accepted ROW handoff into the native'):
            check(item not in text and item not in data, 'hardware path executed in virtual test')
    if screen:
        check(b'isolated screen test tree selected' in text and
              b'TB-J706F display test on QEMU virt' in text and b'/344064K' in text,
              'unexpected screen tree or memory')
        check(b'accepted ROW handoff into the native board tree' not in text and
              tag + b'DSI-READY' not in text and tag + b'GOODIX-READY' not in text,
              'physical display marker on the virtual path')
    if ack:
        check(b'isolated ACK test tree selected' in text,
              'ACK tree selection')
        check(b'TB-J706F isolated ACK test on QEMU virt' in text and b'/344064K' in text,
              'ACK memory budget and machine')
        check(b'accepted ROW handoff into the native board tree' not in text,
              'full board exposed during the diagnostic')
    check(b'Run /init as init process' in text and b'reboot: Restarting system' in text,
          'missing init/reboot messages')
    print(f'PASS {mode}: init, timer, normal restart and console RAM ({count} bytes)')


def stalled_init():
    # Make an ephemeral VM-only copy. Never modify the input or publish this image.
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        fixture = Path(tmp)/'stall'
        source = Path(__file__).resolve().with_name('deadline.S')
        sp.run(['clang', '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-static',
                '-nostdlib', '-Wl,--build-id=none,-s,-z,max-page-size=4096',
                source, '-o', fixture], check=True)
        archive = cpio.read_bytes()
        at = archive.index(b'init\0')
        header = at - 110
        check(archive[header:header+6] == b'070701', 'init cpio header')
        size = int(archive[header+54:header+62], 16)
        start = (at + 5 + 3) & ~3
        check(archive[start:start+4] == b'\x7fELF', 'init ELF offset')
        code = fixture.read_bytes()
        check(0 < len(code) <= size, 'test ELF size')
        modified = archive[:start] + code.ljust(size, b'\0') + archive[start+size:]
        copy = Path(tmp)/'timeout.gz'
        copy.write_bytes(gzip.compress(wrap(image.replace(archive, modified)), mtime=0))
        run('deadline', [], copy)


check(image.count(cpio.read_bytes()) == 1, 'internal and external initramfs mismatch')
sp.run(base + ['-machine', 'dumpdtb=virt.dtb'], cwd=work, check=True, stderr=sp.DEVNULL)
run('normal', ['-initrd', str(cpio)])
(work/'bad.cpio').write_bytes(b'UNTRUSTED ramdisk')
run('override', ['-initrd', str(work/'bad.cpio'), '-append',
                 'init=/UNTRUSTED rdinit=/UNTRUSTED root=/dev/vda panic=0'])
# Each fixture accepts only its corresponding input memory layout.
run('reject-memory', ['-m', '160M'])
if smp:
    run('reject-cpus', ['-smp', '4'])
stalled_init()
