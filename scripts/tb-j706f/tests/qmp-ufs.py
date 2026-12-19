#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare linked ARM64 table data to the Lenovo single-lane UFS calibration."""
import argparse
from hashlib import sha256
from pathlib import Path
import re
import struct
import subprocess

# Sorted little-endian offset/value pairs from Lenovo's
# drivers/phy/qualcomm/phy-qcom-ufs-qmp-v3.h, rate A, then rate B overlay.
# The power-down control entry contributes only its SW_PWRDN bit.
RATE_A = 'f3d7e86133e3088a97578a62f3f3e7bffbb39be0b15e108e5c6ee4ab2fae64ed'
RATE_B = 'ebb8300015a9b331fe0c90dc55a0cb6242f6294a244e867bed2dd4554388801e'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(settings):
    return sha256(b''.join(struct.pack('<II', *p) for p in sorted(settings.items()))).hexdigest()


def validate(ro, symbols, links):
    def data(name):
        off, size = symbols[name]
        require(off + size <= len(ro), 'invalid object range')
        return ro[off:off+size]

    # The OF identifier must resolve to the board profile, not just be present.
    match, = [k for k in symbols if k.endswith('qmp_ufs_of_match_table')]
    start = symbols[match][0]
    records = data(match)
    require(len(records) % 200 == 0, 'unexpected ARM64 OF record layout')
    for name, target in [('lenovo,tb-j706f-qmp-ufs-phy', 'tb_j706f_ufsphy_cfg'),
                         ('qcom,sm7150-qmp-ufs-phy', 'sm7150_ufsphy_cfg'),
                         ('qcom,sc7180-qmp-ufs-phy', 'sm7150_ufsphy_cfg')]:
        record, = [i for i in range(0, len(records), 200)
                   if records[i+64:i+192].split(b'\0')[0] == name.encode()]
        require(links[start+record+192] == symbols[target][0], 'PHY match for ' + name)
    profile = 'tb_j706f_ufsphy_cfg'
    cfg = data(profile)

    def linked(offset, name):
        require(links.get(symbols[profile][0]+offset) == symbols[name][0], 'table pointer ' + name)
        return data(name)

    def number(offset):
        return struct.unpack_from('<I', cfg, offset)[0]

    require(len(cfg) == 312 and number(0) == 1 and number(16) == 3,
            'expected one lane at up to HS gear 3')
    bases = struct.unpack('<6H', linked(8, 'qmp_ufs_offsets'))
    require(bases == (0, 0xc00, 0x400, 0x600, 0x800, 0xa00), 'wrong QMP layout')
    regs = struct.unpack('<4I', linked(296, 'ufsphy_v3_regs_layout'))
    require(regs == (0, 0, 0x160, 4) and cfg[304], 'wrong power, reset or ready registers')
    rails = linked(280, 'sm7150_ufsphy_vreg_l')
    require(number(288) == 2 and struct.unpack('<16xI20xI4x', rails) == (62900, 18300),
            'wrong PHY supply loads')
    require(not any(cfg[104:280]) and not any(104 <= at-symbols[profile][0] < 280
                                               for at in links), 'unexpected extra overlay')

    settings = {bases[1] + regs[3]: 1}
    for at, name, base in [(24, 'sdm845_ufsphy_serdes', bases[0]),
                           (40, 'sdm845_ufsphy_tx', bases[2]),
                           (56, 'tb_j706f_ufsphy_rx', bases[3]),
                           (72, 'tb_j706f_ufsphy_pcs', bases[1]),
                           (88, 'sdm845_ufsphy_hs_b_serdes', bases[0])]:
        table = linked(at, name)
        require(number(at + 8) * 24 == len(table), 'invalid length ' + name)
        if at == 88:
            require(len(settings) == 66 and digest(settings) == RATE_A, 'rate A mismatch')
            require(len(table) == 24, 'rate B must have one override')
        for off, value, mask in struct.iter_unpack('<II8xB7x', table):
            require(off < 0x200 and not off % 4 and mask == 0xff and value <= 255,
                    'unexpected register entry')
            addr = base + off
            require((addr in settings) == (at == 88), 'unexpected register overlap')
            settings[addr] = value
    require(0xdc4 not in settings and digest(settings) == RATE_B, 'rate B mismatch')
    return settings


def object_data(path):
    elf = path.read_bytes()
    require(elf[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<HH', elf, 16) == (1, 183),
            'expected a little-endian relocatable ARM64 object')
    sections = subprocess.check_output(['llvm-readelf', '-SW', path], text=True)
    table = subprocess.check_output(['llvm-objdump', '-t', path], text=True)
    relocs = subprocess.check_output(['llvm-readelf', '-rW', path], text=True)
    info = re.search(r'\]\s+\.rodata\s+PROGBITS\s+\w+\s+(\w+)\s+(\w+)', sections)
    offset, size = (int(x, 16) for x in info.groups())
    ro = elf[offset:offset+size]
    symbols = {name: (int(off, 16), int(length, 16))
               for off, length, name in re.findall(
                   r'^(\w+)\s+\w+\s+O\s+\.rodata\s+(\w+)\s+(\w+)$', table, re.M)}
    section = relocs.split("Relocation section '.rela.rodata'")[1].split('\n\n')[0]
    links = {int(at, 16): int(value, 16) for at, value in re.findall(
        r'^(\w+)\s+\w+\s+R_AARCH64_ABS64\s+\w+\s+\.rodata \+ (\w+)$', section, re.M)}
    return ro, symbols, links


def check_host(path):
    ro, symbols, links = object_data(path)
    off, length = symbols['ufs_qcom_j706f_drvdata']
    require(length == 8 and struct.unpack_from('<IB', ro, off) == (0, 1),
            'expected Lenovo PHY retention setting without unrelated host quirks')
    table, = [name for name in symbols if name.endswith('ufs_qcom_of_match')]
    start, size = symbols[table]
    entries = {ro[j+64:j+192].split(b'\0')[0]: links.get(j+192)
               for j in range(start, start+size, 200)}
    require(entries[b'lenovo,tb-j706f-ufshc'] == off and entries[b'qcom,ufshc'] is None,
            'UFS power policy must be specific to this board')
    print('PASS compiled UFS controller requests link power-down only for the board profile')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('object', type=Path)
    parser.add_argument('--host', type=Path)
    args = parser.parse_args()
    if args.host:
        check_host(args.host)
    ro, symbols, links = object_data(args.object)
    validate(ro, symbols, links)
    # Exercise independently changed data, table length, and OF profile selection.
    failures = 0
    for name, field in [('tb_j706f_ufsphy_cfg', 0), ('tb_j706f_ufsphy_cfg', 64),
                        ('tb_j706f_ufsphy_rx', 16 * 24 + 4), ('tb_j706f_ufsphy_pcs', 5 * 24 + 4),
                        ('tb_j706f_ufsphy_pcs', 6 * 24 + 4), ('sdm845_ufsphy_hs_b_serdes', 4)]:
        wrong = bytearray(ro)
        wrong[symbols[name][0]+field] ^= 1
        try:
            validate(wrong, symbols, links)
        except ValueError:
            failures += 1
    wrong = dict(links)
    ptr = ro.index(b'lenovo,tb-j706f-qmp-ufs-phy\0') + 128
    wrong[ptr] = symbols['sm7150_ufsphy_cfg'][0]
    try:
        validate(ro, symbols, wrong)
    except ValueError:
        failures += 1
    require(failures == 7, 'accepted an invalid calibration fixture')
    print('PASS 66 one-lane UFS rate A/B settings, power offsets and 7 invalid inputs')


if __name__ == '__main__':
    main()
