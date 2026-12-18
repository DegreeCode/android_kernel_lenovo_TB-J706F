#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the diagnostic kernel, embedded trees, built-in archive and PID 1."""
import argparse
import gzip
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import zlib


def require(ok, why):
    if not ok:
        raise ValueError(why)


def check_cpio(blob, init):
    expected = {
        b'dev': (0o40755, 0, 0, b''),
        b'dev/console': (0o20600, 5, 1, b''),
        b'dev/kmsg': (0o20200, 1, 11, b''),
        b'init': (0o100700, 0, 0, init),
    }
    offset = 0
    while True:
        require(blob[offset:offset+6] == b'070701', 'bad initramfs header')
        fields = [int(blob[offset+i:offset+i+8], 16) for i in range(6, 110, 8)]
        offset += 110
        n = fields[11]
        path = blob[offset:offset+n]
        require(len(path) == n and path.endswith(b'\0'), 'bad initramfs name')
        offset = (offset + n + 3) & ~3
        if path == b'TRAILER!!!\0':
            require(not expected and not fields[6] and not any(blob[offset:]), 'unexpected trailer')
            return
        size = fields[6]
        require(not fields[2] and not fields[3], 'unexpected ownership')
        actual = (fields[1], fields[9], fields[10], blob[offset:offset+size])
        require(expected.pop(path[:-1], None) == actual, 'unexpected initramfs entry')
        offset = (offset + size + 3) & ~3


def check(out, profile):
    release = (out/'include/config/kernel.release').read_text().strip()
    require(re.fullmatch(r'6\.18\.\d+-j706f-ramdiag', release), 'release mismatch')
    config = (out/'.config').read_bytes()
    lines = config.decode().splitlines()
    wanted = Path(__file__).resolve().parents[3]/'arch/arm64/configs/tb-j706f-diagnostic.config'
    smp = profile == 'smp'
    configs = [wanted]
    if smp:
        configs.append(wanted.with_name('tb-j706f-diagnostic-smp.fragment'))
    requested = {line.split('=', 1)[0]: line for config_file in configs
                 for line in config_file.read_text().splitlines() if line.startswith('CONFIG_')}
    for line in requested.values():
        require(lines.count(line) == 1, 'missing configuration ' + line)
    require(('CONFIG_TB_J706F_RAM_SMP=y' in lines) == smp, 'wrong CPU profile')
    disabled = '''
        BLOCK MODULES NET PCI HOTPLUG_CPU SCSI SCSI_UFSHCD MMC MTD USB_SUPPORT USB_GADGET
        USB_DWC3 MD BLK_DEV_DM ARCH_QCOM REGULATOR WATCHDOG CPU_FREQ CPU_IDLE
        I2C SPI DRM SOUND PWM INPUT SUSPEND HIBERNATION KEXEC
        EFI DEVTMPFS DEVMEM DEBUG_FS PROC_FS CONFIGFS_FS COREDUMP SYSVIPC
        BINFMT_SCRIPT BINFMT_MISC BOOT_CONFIG PSTORE_PMSG PSTORE_FTRACE
        PSTORE_BLK UEVENT_HELPER EXT4_FS F2FS_FS EROFS_FS SQUASHFS
    '''.split()
    for key in disabled:
        require(not any(line.startswith('CONFIG_' + key + '=') for line in lines),
                'unexpected setting ' + key)
    # ARM64 selects the power supply and reset classes even on allnoconfig.
    # They have no charger or platform reset driver in this build.
    for line in lines:
        if line.startswith(('CONFIG_BATTERY_', 'CONFIG_CHARGER_', 'CONFIG_POWER_RESET_',
                            'CONFIG_REGULATOR_', 'CONFIG_WATCHDOG_')):
            require(not line.endswith(('=y', '=m')), 'unexpected power driver ' + line)
    raw = (out/'arch/arm64/boot/Image').read_bytes()
    compressed = (out/'arch/arm64/boot/Image.gz').read_bytes()
    require(raw[56:60] == b'ARMd' and gzip.decompress(compressed) == raw, 'arm64 image mismatch')
    offset, span, flags = struct.unpack_from('<QQQ', raw, 8)
    require(offset == 0 and len(raw) <= span <= 0x01000000 and flags == 10,
            'unexpected kernel placement requirements')
    at = raw.index(b'IKCFG_ST' + bytes.fromhex('1f8b'))
    decoder = zlib.decompressobj(31)
    require(decoder.decompress(raw[at+8:]) == config and decoder.eof and
            decoder.unused_data.startswith(b'IKCFG_ED'), 'embedded config')
    require(b'Linux version ' + release.encode() + b' ' in raw, 'image version')
    cpio = (out/'diag.cpio').read_bytes()
    require(raw.count(cpio) == 1 and cpio == (out/'usr/initramfs_inc_data').read_bytes(),
            'built-in initramfs mismatch')
    init = (out/'diag/init').read_bytes()
    require(init[:6] == bytes.fromhex('7f454c460201') and
            struct.unpack_from('<HH', init, 16) == (2, 183), 'init ELF')
    require('INTERP' not in subprocess.check_output(['readelf', '-l', out/'diag/init'], text=True),
            'unexpected interpreter')
    check_cpio(cpio, init)
    tag = b'J706F-DIAG-v3 ' if smp else b'J706F-DIAG-v2 '
    require(tag + b'START' in init and tag + b'PASS-RESTART' in init, 'PID 1 profile')
    require((tag + b'CPU-TIMERS-8-PASS' in init) == smp, 'CPU check mismatch')
    suffix = '-smp' if smp else ''
    for name in ['diag', 'virt']:
        dtb = (out/f'arch/arm64/kernel/j706f-{name}{suffix}.dtb').read_bytes()
        require(raw.count(dtb) == 1, 'embedded tree ' + name)
    symbols = {line.split()[-1] for line in (out/'System.map').read_text().splitlines() if line}
    require({'j706f_diag_handoff', 'ramoops_probe', 'psci_sys_reset', 'diag_reset'} <= symbols,
            'missing diagnostic hooks')
    require(not symbols.intersection({'ufshcd_init', 'mmc_add_host', 'submit_bio',
                                      'blk_mq_alloc_disk', 'mount_bdev', 'mount_block_root', 'usb_add_gadget_udc'}),
            'storage or USB symbols present')
    require({'ttynull_open', 'diag_report'} <= symbols, 'console or diagnosis missing')
    print(f'PASS {release} {profile}, {len(disabled)} excluded features, four-entry static initramfs')
    print(f'Image.gz {len(compressed)} bytes, sha256 {hashlib.sha256(compressed).hexdigest()}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('out', type=Path)
    parser.add_argument('--profile', choices=('single', 'smp'), default='single')
    args = parser.parse_args()
    check(args.out, args.profile)
