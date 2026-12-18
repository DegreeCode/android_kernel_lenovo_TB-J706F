#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the full ACK payload from the ROW arm64 offset in disposable QEMU virt."""
import argparse
import gzip
import json
from pathlib import Path
import socket
import subprocess as sp
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'diagnostic'))
from row_image import ALIGN, BRANCH, HEADER, MAGIC, NOP, PAD, ROW_OFFSET, loader_envelope


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def payload(out):
    arm = out / 'arch/arm64'
    raw = (arm/'boot/Image').read_bytes()
    require(gzip.decompress((arm/'boot/Image.gz').read_bytes()) == raw, 'Image.gz mismatch')
    require('CONFIG_TB_J706F_ROW_HANDOFF=y' in (out/'.config').read_text().splitlines(),
            'handoff must be enabled')
    require(raw.count((arm/'kernel/j706f-native.dtb').read_bytes()) == 1 and
            b'TB-J706F: accepted ROW handoff' in raw and b'J706F-DIAG-v' not in raw,
            'not a native ROW kernel')
    _, _, offset, span, flags, r1, r2, r3, magic, pe = HEADER.unpack_from(raw)
    require(offset == r1 == r2 == r3 == 0 and magic == MAGIC and flags == 10,
            'unexpected arm64 kernel header')
    require(raw[:2] == b'MZ' and pe == 64 and raw[pe:pe+6] == b'PE\0\0\x64\xaa',
            'expected the original ARM64 EFI entry point')
    require(ALIGN + span <= 80 * 1024 * 1024, 'kernel exceeds low RAM window')
    # The outer header targets a non-EFI loader. Keep the EFI image intact.
    encoded = gzip.compress(loader_envelope(raw, span), mtime=0)
    test = gzip.decompress(encoded)
    nop, branch, start, length, f, a, b, c, marker, efi = HEADER.unpack_from(test)
    require(nop == NOP and branch >> 26 == BRANCH >> 26, 'entry instructions')
    dest = 4 + 4 * (branch & 0x03ffffff)
    require(dest == PAD and start == ROW_OFFSET and start + dest == ALIGN,
            'unaligned entry')
    require(length == span + dest and f == flags and a == b == c == efi == 0 and
            marker == magic, 'unexpected loader fields')
    require(not any(test[HEADER.size:dest]) and test[dest:] == raw, 'inner Image altered')
    print(f'PASS full arm64 entry at {start:#x} + {dest:#x}, {span} bytes in RAM')
    return encoded


def reject(directory, image):
    # A virt machine with a downstream root name still has the wrong CPU,
    # RAM and interrupt layout. The real early hook must reject it via PSCI.
    vm = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-accel', 'tcg',
          '-cpu', 'max', '-m', '1536M', '-smp', '2', '-nodefaults',
          '-no-user-config', '-display', 'none', '-nic', 'none']
    dtb = directory/'incompatible.dtb'
    sp.run(vm + ['-machine', 'dumpdtb=' + str(dtb)], check=True, timeout=30,
           stderr=sp.DEVNULL)
    sp.run(['fdtput', '-ts', dtb, '/', 'compatible', 'qcom,sdmmagpiep-idp',
            'qcom,sdmmagpiep', 'qcom,idp'], check=True)
    for prop, value in [('qcom,msm-id', 366), ('qcom,board-id', 34)]:
        sp.run(['fdtput', '-tu', dtb, '/', prop, str(value), '0'], check=True)
    require(sp.check_output(['fdtget', '-ts', dtb, '/psci', 'method']).strip() == b'hvc',
            'missing virtual PSCI conduit')
    cmd = vm + ['-kernel', image, '-dtb', dtb, '-no-reboot', '-no-shutdown',
                '-serial', 'file:reject.log', '-qmp', 'unix:qmp,server=on,wait=off',
                '-append', 'console=ttyAMA0 panic=0']
    proc = sp.Popen(cmd, cwd=directory)
    try:
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(35)
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline:
                try:
                    sock.connect(str(directory/'qmp'))
                    break
                except (ConnectionRefusedError, FileNotFoundError):
                    require(proc.poll() is None, 'QEMU exited before reset')
                    time.sleep(0.02)
            else:
                raise TimeoutError('QMP not available')
            with sock.makefile('rb') as channel:
                require('QMP' in json.loads(channel.readline()), 'missing QMP greeting')
                sock.sendall(b'{"execute":"qmp_capabilities"}\n')
                reset = False
                while time.monotonic() < deadline:
                    event = json.loads(channel.readline())
                    require('error' not in event, 'QMP failure')
                    if event.get('event') == 'SHUTDOWN':
                        data = event['data']
                        reset = data.get('guest') and data.get('reason') == 'guest-reset'
                    if event.get('event') == 'STOP':
                        break
                require(reset and not (directory/'reject.log').read_bytes(),
                        'rejected tree reached normal boot or failed to reset')
                sock.sendall(b'{"execute":"quit"}\n')
                require(proc.wait(timeout=10) == 0, 'QEMU failed to exit')
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    print('PASS inconsistent firmware rejected by the ARM64 guest before probing devices')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    out = args.out.resolve()
    work = out/'pearl-vm'
    initrd = work/'initramfs.cpio'
    require(initrd.is_file(), 'run vm.sh first')
    with tempfile.TemporaryDirectory(dir=work, prefix='row-') as tmp:
        directory = Path(tmp)
        image = directory/'row.gz'
        image.write_bytes(payload(out))
        log = work/'row.log'
        sp.run(['bash', HERE/'vm-virt.sh', image, initrd, log, '8'], check=True)
        records = log.read_bytes()
        require(b'J706F VM PASS' in records and b'Kernel image misaligned' not in records,
                'failed to boot the relocated kernel')
        print('PASS eight virtual CPUs reached PID 1 and completed the interface tests')
        reject(directory, image)


if __name__ == '__main__':
    main()
