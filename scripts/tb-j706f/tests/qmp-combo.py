#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare SM7150 USB3 QMP register values with the Lenovo initialization map."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess

src = Path(__file__).resolve().parents[3] / 'drivers/phy/qualcomm'
driver = (src / 'phy-qcom-qmp-combo.c').read_text()
# SHA-256 of sorted (big-endian offset, big-endian value) pairs. No delay
# cells or terminator. Reproduce with --stock and the original merged trees.
EXPECTED = 'a22e846b7786a7e246f216525da0e287a344f4b4c8d423028028708d0499d947'


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def structure(name):
    return driver.split(' ' + name + ' = {', 1)[1].split('\n};', 1)[0]


def digest(entries):
    require(len(entries) == len(dict(entries)) == 109, 'overlap or missing settings')
    require(all(0 <= o <= 0x2ffc and not o % 4 and 0 <= v <= 255 for o, v in entries),
            'invalid register')
    return hashlib.sha256(b''.join(struct.pack('>II', *item) for item in sorted(entries))).hexdigest()


def check_object(path, layout, expected):
    # Inspect the actual ARM64 table bytes, independently of header parsing.
    obj = path.read_bytes()
    require(obj[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<HH', obj, 16) == (1, 183),
            'expected ARM64 ELF object')
    sections = subprocess.check_output(['readelf', '-SW', path], text=True)
    symbols = subprocess.check_output(['llvm-objdump', '-t', path], text=True)
    section = re.search(r'\]\s+\.rodata\s+PROGBITS\s+\w+\s+(\w+)\s+(\w+)', sections)
    base, size = (int(x, 16) for x in section.groups())

    def data(symbol):
        row = re.search(r'^(\w+)\s+l\s+O\s+\.rodata\s+(\w+)\s+' + symbol + r'$',
                        symbols, re.M)
        offset, length = (int(x, 16) for x in row.groups())
        require(offset + length <= size, 'table outside section')
        return obj[base + offset:base + offset + length]

    # The v3 layout leaves the newer usb3_pcs_aon field unset.
    offsets = struct.unpack('<14H', data('qmp_combo_offsets_v3'))
    require(offsets == (0, 0x1200, 0x1400, 0x1600, 0x1800, 0x1000, 0x1a00,
                        0x1c00, 0, 0x1f00, 0x2000, 0x2200, 0x2600, 0x2a00),
            'unexpected v3 layout')
    programmed = []
    for table, lanes in layout:
        for off, val, mask in struct.iter_unpack('<II8xB7x', data(table)):
            require(mask == 0xff, 'unexpected lane mask')
            programmed.extend((lane + off, val) for lane in lanes)
    require(sorted(programmed) == sorted(expected), 'compiled table mismatch')
    require(digest(programmed) == EXPECTED, 'compiled USB3 initialization')
    print('PASS compiled ARM64 QMP offsets and register tables')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stock', type=Path, nargs='+', default=[])
    parser.add_argument('--object', type=Path)
    args = parser.parse_args()
    names = {}
    # Offsets are relative to a specific sub-block. UFS and PCIe reuse them.
    for block in ('pcs', 'qserdes-txrx', 'qserdes-com'):
        path = src / f'phy-qcom-qmp-{block}-v3.h'
        names.update((k, int(v, 16)) for k, v in re.findall(
            r'^#define\s+((?:QSERDES_V3|QPHY_V3)_\w+)\s+(0x[0-9a-fA-F]+)', path.read_text(), re.M))
    cfg = structure('sm7150_usb3dpphy_cfg')
    require(re.search(r'\.compatible\s*=\s*"qcom,sm7150-qmp-usb3-dp-phy",\s*'
                      r'\.data\s*=\s*&sm7150_usb3dpphy_cfg,', driver), 'PHY match')
    require(re.search(r'\.offsets\s*=\s*&qmp_combo_offsets_v3,', cfg), 'layout')
    offsets = dict(re.findall(r'\.(\w+)\s*=\s*(0x[0-9a-f]+)', structure('qmp_combo_offsets_v3')))
    result = []
    layout = []
    for group, bases in [('serdes', ['usb3_serdes']), ('tx', ['txa', 'txb']),
                         ('rx', ['rxa', 'rxb']), ('pcs', ['usb3_pcs'])]:
        table = re.search(r'\.' + group + r'_tbl\s*=\s*(\w+),', cfg)[1]
        require(re.search(r'\.' + group + r'_tbl_num\s*=\s*ARRAY_SIZE\(' + table + r'\)', cfg),
                'table size ' + table)
        layout.append((table, [int(offsets[k], 16) for k in bases]))
        block = structure(table + '[]')
        values = re.findall(r'QMP_PHY_INIT_CFG\((\w+),\s*(0x[0-9a-f]+)\)', block)
        require(len(values) == block.count('QMP_PHY_INIT_CFG'), 'unhandled table entry')
        for base in bases:
            result.extend((int(offsets[base], 16) + names[k], int(v, 16)) for k, v in values)
    require(digest(result) == EXPECTED, 'SM7150 USB3 tuning mismatch')
    if args.object:
        check_object(args.object, layout, result)
    for dtb in args.stock:
        data = subprocess.check_output(['fdtget', '-tx', dtb, '/soc/ssphy@88e8000',
                                        'qcom,qmp-phy-init-seq'], text=True)
        values = [int(v, 16) for v in data.split()]
        require(len(values) == 330 and values[-3:] == [0xffffffff, 0xffffffff, 0],
                'sequence terminator')
        require(not any(values[2::3]), 'nonzero delays need separate review')
        require(digest(list(zip(values[:-3:3], values[1:-3:3]))) == EXPECTED, 'stock map')
    print('PASS 109 SM7150 USB3 PHY settings across SERDES, both lanes and PCS')


if __name__ == '__main__':
    main()
