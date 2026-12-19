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

from row_image import TAGS, TOUCH_NAMES, image_tag, unwrap, wrap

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
touch_bias = tag == TAGS['touch-bias']
touch_power = touch_bias or tag == TAGS['touch-power']
touch_owner = tag == TAGS['touch-owner']
touch_sync = tag == TAGS['touch-sync']
touch_ao = tag == TAGS['touch-ao']
touch_inherit = tag == TAGS['touch-inherit']
touch_votes = touch_inherit or tag == TAGS['touch-votes']
touch_rpmh = touch_votes or tag == TAGS['touch-rpmh']
touch_bob = touch_rpmh or tag == TAGS['touch-bob']
touch = tag in TOUCH_NAMES
pins = icc or touch or tag == TAGS['pins']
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
if touch_bob:
    touch_events = [
        'TOUCH BEGIN fixture=1 capture=1',
        'TOUCH SOURCE hz=19200000 branches=3',
        'TOUCH AO users=1 level=64 arc=6',
        'TOUCH DEFAULT mv=3296 sleep=2 wake=6 active=6 words=6',
        'TOUCH SYNC mask=15 cx=3 mx=3 mx_level=64 arc=24',
        'TOUCH FIRST both=2 survivor=11 users=1 full=8 single=9 off=11',
        'TOUCH SECOND both=2 survivor=7 users=1 full=14 single=15 off=17',
        'TOUCH FLOOR users=1 cx=3 mx=3 arc=30',
        'TOUCH CLOSED bob=1 cx=1 mask=15 retained=1 users=0 submitted=0 transfers=0',
        'TOUCH END result=0',
    ]
    if touch_rpmh:
        from row_image import rpmh_release
        rpmh_banner = b'Linux version ' + rpmh_release(TOUCH_NAMES[tag].decode()).encode() + b' '
        rpmh_tree = b'TB-J706F: isolated ' + TOUCH_NAMES[tag] + b' test tree selected'
        touch_events[:0] = ['RPMH BEGIN fixture=1', 'RPMH VIRTUAL hardware=0']
        touch_events.append('RPMH END samples=0 stable=0 added=0 result=0')
        if touch_votes:
            touch_events.extend(['VOTES BEGIN fixture=1', 'VOTES VIRTUAL hardware=0',
                                 'VOTES END samples=0 stable=0 result=0'])
        if touch_inherit:
            touch_events.extend(['INHERIT BEGIN fixture=1', 'INHERIT VIRTUAL hardware=0',
                                 'INHERIT END samples=0 stable=0 result=0'])
elif touch_ao:
    touch_events = [
        'TOUCH BEGIN fixture=1 capture=1',
        'TOUCH SOURCE hz=19200000 branches=3 shared=0 dummy=1',
        'TOUCH AO users=1 level=64 arc=6',
        'TOUCH ACQUIRE users=1 rail=2 arc=12 cx_max=6 mx_max=6',
        'TOUCH SYNC mask=15 cx=3 mx=3 mx_level=64 arc=24',
        'TOUCH JOIN users=2 rail=2',
        'TOUCH HANDOFF users=1 rail=2',
        'TOUCH RELEASE users=0 rail=3 arc=30',
        'TOUCH FLOOR users=1 active_cx=3 active_mx=3 wake_cx=3 wake_mx=3 sleep=0',
        'TOUCH CLOSED rail=1 cx=1 mask=15 retained=1 submitted=0 transfers=0',
        'TOUCH END result=0',
    ]
elif touch_sync:
    touch_events = [
        'TOUCH BEGIN fixture=1 capture=1',
        'TOUCH ACQUIRE users=1 rail=2 arc=6 cx_max=6 mx_max=6',
        'TOUCH SYNC mask=15 cx=3 mx=3 mx_level=64 arc=18',
        'TOUCH JOIN users=2 rail=2',
        'TOUCH HANDOFF users=1 rail=2',
        'TOUCH RELEASE users=0 rail=3 arc=24 zero=1',
        'TOUCH CLOSED rail=1 cx=1 mask=0 submitted=0 transfers=0',
        'TOUCH END result=0',
    ]
elif touch_owner:
    touch_events = [
        'TOUCH BEGIN fixture=1 capture=1',
        'TOUCH ACQUIRE users=1 mv=3000 level=64 rail=2 arc=6',
        'TOUCH RELEASE users=0 rail=3 arc=12 cx_max=6 mx_max=6',
        'TOUCH CLOSED rail=1 cx=1 submitted=0 transfers=0',
        'TOUCH END result=0',
    ]
elif touch:
    touch_events = ['TOUCH VM-PASS']
if touch:
    required[3:3] = touch_events
markers = [tag + s.encode() for s in required]
base = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'max',
        '-accel', 'tcg', '-m', '512M' if ack or screen or power else '128M', '-smp', '8' if smp else '1', '-nodefaults',
        '-no-user-config', '-display', 'none', '-nic', 'none']


def check(ok, message):
    if not ok:
        raise ValueError(message)


def check_touch(buf):
    # Also run this on the stalled-init image. The fixture must finish
    # before PID 1, with no physical observations or transfer markers.
    check(set(re.findall(rb'J706F-DIAG-v\d+ ', buf)) == {tag}, 'mixed touch versions')
    if touch_rpmh:
        check(buf.count(b'Linux version ') == buf.count(rpmh_banner) == 1 and
              buf.count(b'TB-J706F: isolated ') == buf.count(rpmh_tree) == 1 and
              buf.index(rpmh_banner) < buf.index(rpmh_tree) < buf.index(tag + b'WATCH-BEGIN'),
              'unexpected diagnostic release or RPMh source selection')
    events = [line.partition(tag)[2] for line in buf.splitlines() if tag in line]
    expected = [event.encode() for event in touch_events]
    prefixes = (b'TOUCH', b'RPMH ', b'RSC ', b'VOTES ', b'INHERIT ')
    check([event for event in events if event.startswith(prefixes)] == expected,
          'unexpected touch fixture or physical operation')
    check(events.count(b'VIRTUAL providers=0') == 1 and
          events.index(b'VIRTUAL providers=0') < events.index(expected[0]) and
          buf.index(tag + expected[-1]) < buf.index(b'Run /init as init process'),
          'touch simulation out of order')


def check_kms(buf):
    check(set(re.findall(rb'J706F-DIAG-v\d+ ', buf)) == {tag}, 'mixed KMS versions')
    tracks = []
    duration = 0
    for phase in range(3):
        prefix = f'KMS TRACK phase={phase} '.encode()
        record = re.search(tag + prefix + rb'samples=(\d+) us=(\d+) gap=(\d+)', buf)
        check(record, f'missing DSI tracking phase {phase}')
        samples, elapsed, gap = map(int, record.groups())
        # Stop at the first sample at or beyond 100 ms. The largest gap
        # must fit alongside all other gaps, each at least 200 us.
        check(2 <= samples <= 512 and 100_000 <= elapsed <= 125_000 and
              200 <= gap <= 5_000 and elapsed - gap < 100_000 and
              200 * (samples - 2) + gap <= elapsed <= gap * (samples - 1),
              f'invalid DSI timing in phase {phase}')
        # In the fixture both hosts become busy on sample 2 of each
        # six-sample cycle, except while automatic refresh is stopped.
        seen = 0 if phase == 1 else 3
        rises = 0 if phase == 1 else (samples + 3) // 6
        tracks.append(prefix + (f'samples={samples} us={elapsed} gap={gap} seen={seen} '
                                f'idle=3 rises0={rises} rises1={rises} fifo=0').encode())
        duration += elapsed

    # The simulated in-flight request clears by the first poll.
    drain = re.search(tag + rb'KMS DRAIN samples=1 us=(\d+)', buf)
    check(drain and 2_000 <= int(drain[1]) < 84_000, 'unexpected DSI drain')
    drain_us = int(drain[1])
    duration += drain_us

    # Both simulated hosts already have DONE latched before each kick.
    # Samples 2..5 are busy and sample 6 is idle after four >=80 us sleeps.
    frames = []
    frame_us = []
    for index in range(33):
        prefix = f'KMS FRAME index={index} samples=5 us='.encode()
        record = re.search(tag + prefix + rb'(\d+)', buf)
        check(record and 320 <= int(record[1]) < 200_000, f'unexpected dual DSI frame {index}')
        elapsed = int(record[1])
        frame_us.append(elapsed)
        frames.append(prefix + str(elapsed).encode() + b' busy=3 fresh=0 idle=1 fifo=0 under=0')
    # The 31 ADVANCE calls run inside the timed presentation below.
    duration += frame_us[0] + frame_us[32]

    # Compare full lines so unplanned operations, errors or duplicates fail.
    phases = [
        b'SPLASH ADOPTED', b'MDP LINKED', b'KMS ROUTE ctl=0 mixers=3', b'KMS REGISTERED',
        b'START', b'CONSOLE-PASS', b'PID1-ARM64-RAM', b'CPU-TIMERS-8-PASS',
        b'KMS OPEN', b'KMS MODE-OK', b'KMS BUFFER-OK',
        b'KMS DSI link=0 w=1280 h=1600 wc=3841 fmt=8 mode=5 dsc=0 dt=57 under=0',
        b'KMS DSI link=1 w=1280 h=1600 wc=3841 fmt=8 mode=5 dsc=0 dt=57 under=0',
        b'KMS HANDOVER', b'KMS MIXER index=0 width=1280 height=1600',
        b'KMS MIXER index=1 width=1280 height=1600', b'KMS SNAPSHOT-OK',
        b'KMS SOURCE pipes=2 width=2560 height=1600 pitch=10240 swap=0', b'KMS IDENTITY-OK',
        b'KMS MASTER intf=1 period=2 peer=0', tracks[0], b'KMS TE-OFF', b'KMS AUTO-OFF',
        f'KMS DRAIN samples=1 us={drain_us} busy=0 pending=0'.encode(),
        b'KMS TE-ON', tracks[1], b'KMS SAVED bytes=16384000', frames[0],
        b'KMS COMMIT-OK', b'KMS SHOW', *frames[1:32], b'KMS FRAMES-OK',
        b'KMS RESTORE-BEGIN', frames[32], b'KMS PIXELS-RESTORED',
        b'KMS CONFIG-RESTORED', tracks[2], b'KMS RESUMED',
        b'KMS DISABLED', b'KMS RESTORE-OK', b'KMS USER-PASS', b'TIMER-PASS',
        b'PASS-RESTART', b'KMS UNREGISTERED', b'SPLASH RECHECK', b'SPLASH UNCHANGED',
        b'SPLASH RELEASED', b'MDP FIRMWARE refs=1', b'MDP RESTORED',
    ]
    actual = []
    stamps = {}
    for line in buf.splitlines():
        prefix, _, event = line.partition(tag)
        if not event.startswith(b'KMS') and event not in phases:
            continue
        match = re.search(rb'\[\s*(\d+)\.(\d{6})\]\s*$', prefix)
        check(match, 'missing KMS timestamp')
        stamps[event] = int(match[1]) * 1_000_000 + int(match[2])
        actual.append(event)
    check(actual == phases, 'unexpected KMS transaction sequence ' + repr(actual))
    check(list(stamps.values()) == sorted(stamps.values()), 'KMS timestamps out of order')
    # FRAME is a completion timestamp. Allow for the copy, readback and
    # both simulated DSI links after each 250 ms submission deadline.
    show = stamps[b'KMS SHOW']
    check(stamps[frames[0]] - stamps[b'KMS SAVED bytes=16384000'] >= frame_us[0] and
          stamps[frames[32]] - stamps[b'KMS RESTORE-BEGIN'] >= frame_us[32],
          'impossible first or restore frame timing')
    for index in range(1, 32):
        late = stamps[frames[index]] - show - index * 250_000
        check(frame_us[index] <= late < 250_000, f'unexpected frame {index} timing')
    hold = stamps[b'KMS FRAMES-OK'] - show
    check(8_000_000 <= hold < 8_250_000, 'expected 32 quarter-second intervals')
    check(duration <= stamps[b'KMS DISABLED'] - stamps[b'KMS SNAPSHOT-OK'] - hold < 8_000_000,
          'unexpected KMS transaction timing')
    return stamps


def run(mode, extra, payload=kernel):
    # No disks. Capture the QEMU RAM buffer after a guest-initiated reset.
    log = work / (mode + '.log')
    ram = work / (mode + '.ram')
    ram.unlink(missing_ok=True)
    cmd = base + ['-kernel', str(payload), '-serial', 'stdio',
                  '-no-reboot', '-no-shutdown', '-qmp', 'unix:qmp,server=on,wait=off'] + extra
    if kms and mode in ('normal', 'override'):
        # Host preemption can create artificial gaps in the paired samples.
        # Use virtual time for the fixture only. Keep the emergency restart
        # and rejected-input tests on the original wall clock.
        cmd[cmd.index('tcg')] = 'tcg,thread=single'
        cmd.extend(['-icount', 'shift=0,align=off,sleep=off'])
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
    if touch:
        for buf in (text, data[12:12+count]):
            check_touch(buf)
        if touch_inherit:
            print('PASS virtual touch, RPMh, vote and inheritance checks, zero hardware samples')
        elif touch_votes:
            print('PASS virtual provider cycle and vote observation wrapper, zero hardware samples')
        elif touch_rpmh:
            print('PASS simulated BOB cycle bracketed by virtual RPMh checks, zero hardware samples')
        elif touch_bob:
            print('PASS simulated shared BOB supply and both LDO release orders, no RPMh submissions')
        elif touch_ao:
            print('PASS simulated clock source and active-only requests, no RPMh submissions')
        elif touch_sync:
            print('PASS virtual CX/MX synchronization, L7C handoff and release, no submissions')
        elif touch_owner:
            print('PASS virtual L7C and CX acquisition, captured requests and release, no submissions')
        elif touch_bias:
            print('PASS simulated touch bias guards and restoration, no physical touch transaction')
        elif touch_power:
            print('PASS simulated touch power transaction and restoration, no physical touch transaction')
        else:
            print('PASS simulated GT7386 identification before PID 1, no physical touch transaction')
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
        if touch:
            profile = TOUCH_NAMES[tag]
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
            check(check_kms(text) == check_kms(data[12:12+count]), 'serial and RAM KMS logs differ')
            print('PASS simulated dual DSI activity, INTF1 pause, 32 timed framebuffer updates, '
                  'boot pixel restore and resumed autorefresh')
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
