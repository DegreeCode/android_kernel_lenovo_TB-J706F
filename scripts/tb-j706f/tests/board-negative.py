#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prove that the board checks catch incorrect DT wiring and policies."""
import argparse
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import subprocess
import tempfile

import board

SOC = '/soc@0/'
ZONE = '/thermal-zones/'
GAUGE = SOC + 'geniqup@ac0000/i2c@a8c000'
CPU = '/cpus/cpu@700'
PMIC = SOC + 'spmi@c440000/pmic@'
CASES = [
    ('idle', '/cpus/domain-idle-states/cluster-sleep-1', 'arm,psci-suspend-param', [0x41001244]),
    ('idle', '/cpus/domain-idle-states/cluster-sleep-2', 'arm,psci-suspend-param', [0x4100b244]),
    ('idle', '/psci/power-domain-cpu6', 'power-domains', [0]),
    ('input_power', PMIC + '0/usb-input@1300', 'reg', [0x1100, 0x1300]),
    ('input_power', PMIC + '0/typec@1500', 'status', 'okay'),
    ('input_power', PMIC + '0/usb-vbus-regulator@1100', 'status', 'okay'),
    ('input_power', PMIC + '4/adc@3100/channel@4d', 'qcom,hw-settle-time', [700]),
    ('input_power', '/iio-hwmon', 'io-channels', [1, 9]),
    ('graphics', SOC + 'gpu@5000000', 'iommus', [1, 0, 0]),
    ('graphics', SOC + 'gpu@5000000', 'status', 'okay'),
    ('graphics', SOC + 'gpu@5000000/opp-table/opp-825000000', 'opp-supported-hw', [31]),
    ('graphics', SOC + 'gmu@506a000', 'iommus', [1, 0]),
    ('graphics', SOC + 'remoteproc@8300000', 'firmware-name', 'adsp.mdt'),
    ('cpus', CPU, 'reg', [0, 0x600]),
    ('cpus', CPU, 'enable-method', 'spin-table'),
    ('cpus', '/opp-table-cpu6/opp-2208000000', 'opp-hz', [0, 2304000000]),
    ('cpus', '/cpus/cpu@200/l2-cache', 'next-level-cache', [0]),
    ('thermals', ZONE + 'cpu0-thermal', 'thermal-sensors', [0, 1]),
    ('thermals', ZONE + 'cpu0-thermal/trips/cpu-crit', 'temperature', [150000]),
    ('thermals', ZONE + 'cpu0-thermal/cooling-maps/map0', 'cooling-device', [0]),
    ('thermals', ZONE + 'pm6150l-thermal/trips/trip2', 'type', 'passive'),
    ('usb_device', SOC + 'usb@a6f8800/usb@a600000', 'dr_mode', 'host'),
    ('usb_device', SOC + 'usb@a6f8800/usb@a600000', 'maximum-speed', 'super-speed'),
    ('usb_device', SOC + 'phy@88e2000', 'qcom,hstx-trim-value', [3]),
    ('usb_device', SOC + 'phy@88e2000', 'vdd-supply', [0]),
    ('usb_device', SOC + 'phy@88e8000', 'status', 'okay'),
    ('usb_device', SOC + 'phy@88e8000', 'vdda-phy-supply', [0]),
    ('geni_dma', SOC + 'dma-controller@a00000', 'status', 'disabled'),
    ('geni_dma', SOC + 'dma-controller@800000', 'dma-channel-mask', [0xff]),
    ('geni_dma', SOC + 'geniqup@ac0000', 'iommus', [0, 0x4c3, 0]),
    ('geni_dma', GAUGE, 'dmas', [0, 0, 3, 3, 0, 1, 3, 3]),
    ('fuel_gauge', GAUGE, 'clock-frequency', [1000000]),
    ('fuel_gauge', GAUGE + '/fuel-gauge@55', 'monitored-battery', [1]),
    ('fuel_gauge', GAUGE + '/fuel-gauge@55', 'reg', [0x56]),
    ('fuel_gauge', SOC + 'pinctrl@3500000/gauge-bus-sleep-state', 'function', 'qup13'),
]


def check(dtb, test):
    board.get.cache_clear()
    board.dtb = dtb
    with redirect_stdout(StringIO()):
        getattr(board, test)(SOC)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dtb', type=Path)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    original = args.dtb.read_bytes()
    for test in sorted({case[0] for case in CASES}):
        check(args.dtb, test)
    with tempfile.TemporaryDirectory(dir=args.out) as tmp:
        bad = Path(tmp) / 'invalid.dtb'
        for test, node, prop, value in CASES:
            bad.write_bytes(original)
            data = ['-t', 's', bad, node, prop, value] if isinstance(value, str) else [
                '-t', 'x', bad, node, prop, *(hex(n) for n in value)]
            subprocess.run(['fdtput', *data], check=True)
            try:
                check(bad, test)
            except ValueError:
                continue
            raise AssertionError(f'accepted invalid {node}/{prop}')
    if args.dtb.read_bytes() != original:
        raise AssertionError('board test modified its input')
    print(f'PASS rejected all {len(CASES)} invalid board fixtures')


if __name__ == '__main__':
    main()
