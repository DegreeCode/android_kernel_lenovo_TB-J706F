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
DISPLAY = SOC + 'display-subsystem@ae00000/'
DSI0 = DISPLAY + 'dsi@ae94000'
DSI1 = DISPLAY + 'dsi@ae96000'
UART = SOC + 'geniqup@8c0000/serial@88c000'
WIFI = SOC + 'wifi@18800000'
CC = PMIC + '0/typec@1500'
NB7 = SOC + 'geniqup@ac0000/i2c@a8c000/redriver@19'
UFS = SOC + 'ufshc@1d84000'
UFS_PHY = SOC + 'phy@1d87000'
PTP = SOC + 'geniqup@8c0000/i2c@888000/hid@60'
KBD = GAUGE + '/hid@61'
PM_GPIO = PMIC + '4/gpio@c000'
AUDIO = SOC + 'geniqup@8c0000/i2c@884000'
MIC = AUDIO + '/audio-codec@35'
AMP = AUDIO + '/amplifier@4'
ADSP = SOC + 'remoteproc@62400000'
CDSP = SOC + 'remoteproc@8300000'
MPSS = SOC + 'remoteproc@4080000'
VPU = SOC + 'video-codec@aa00000'
CASES = [
    ('video', VPU, 'status', 'okay'),
    ('video', VPU, 'reg', [0, 0xaa00000, 0, 0x200000]),
    ('video', VPU, 'firmware-name', 'wrong.mdt'),
    ('video', VPU, 'interrupts', [0, 174, 1]),
    ('video', VPU, 'iommus', [1, 0x1081, 4]),
    ('video', VPU, 'power-domain-names', 'venus vcodec1 cx'),
    ('video', VPU, 'memory-region', [1]),
    ('video', VPU, 'clock-names', 'core iface bus cvp_core cvp_bus'),
    ('video', VPU + '/video-decoder', 'compatible', 'venus-encoder'),
    ('video', VPU + '/opp-table/opp-200000000', 'opp-hz', [0, 240000000]),
    ('video', VPU + '/opp-table/opp-200000000', 'required-opps', [1]),
    ('video', SOC + 'clock-controller@ab00000', 'status', 'okay'),
    ('video', SOC + 'clock-controller@ab00000', 'nvmem-cells', [0]),
    ('video', SOC + 'efuse@786018', 'reg', [0, 0x786018, 0, 0x1000]),
    ('video', SOC + 'efuse@786018/video-sku@1', 'bits', [3, 1]),
    ('video', '/reserved-memory/video-iova', 'reg', [0, 0x93400000, 0, 0x500000]),
    ('video', '/reserved-memory/video-iova', 'iommu-addresses', [1, 0, 0, 0, 0x24800000]),
    ('remote', CDSP, 'interrupts-extended', [1, 0, 578, 4]),
    ('remote', CDSP, 'reg', [0, 0x8300000, 0, 0x10000]),
    ('remote', MPSS, 'reg', [0, 0x4080000, 0, 0x4040]),
    ('remote', MPSS, 'qcom,smem-states', [1, 1]),
    ('remote', ADSP, 'power-domain-names', 'cx mx'),
    ('remote', ADSP, 'qcom,qmp', [0]),
    ('remote', ADSP + '/glink-edge/apr', 'qcom,domain', [1]),
    ('remote', ADSP + '/glink-edge', 'qcom,remote-pid', [1]),
    ('remote', '/smp2p-cdsp', 'qcom,smem', [432, 94]),
    ('remote', '/smp2p-adsp', 'interrupts', [0, 172, 4]),
    ('remote', '/smp2p-modem', 'mboxes', [0, 14]),
    ('graphics_irqs', SOC + 'iommu@5040000', 'interrupts',
     [x for n in [229, 231, *range(364, 372)] for x in (0, n, 4 if n < 364 else 1)]),
    ('graphics_irqs', SOC + 'clock-controller@5090000', 'status', 'okay'),
    ('graphics_irqs', SOC + 'gmu@506a000', 'clocks', [1, 0]),
    ('graphics_irqs', SOC + 'iommu@5040000', 'power-domains', [0, 0]),
    ('graphics_irqs', SOC + 'iommu@15000000', '#global-interrupts', [2]),
    ('graphics_irqs', SOC + 'gpu@5000000', 'interrupts', [0, 300, 1]),
    ('graphics_irqs', SOC + 'gmu@506a000', 'interrupt-names', 'gmu hfi'),
    ('audio', SOC + 'remoteproc@62400000', 'status', 'okay'),
    ('audio', AUDIO, 'status', 'okay'),
    ('audio', AUDIO, 'clock-frequency', [1000000]),
    ('audio', SOC + 'pinctrl@3500000/amp-irqs-state', 'pins', 'gpio26 gpio24 gpio68 gpio30'),
    ('audio', MIC, 'status', 'okay'),
    ('audio', MIC, 'dvcc-supply', [0]),
    ('audio', MIC, 'avcc-supply', [0]),
    ('audio', MIC, 'reg', [0x3b]),
    ('audio', AMP + '0', 'status', 'okay'),
    ('audio', AMP + '1', 'sound-name-prefix', 'SPK1'),
    ('audio', AMP + '2', 'interrupts-extended', [1, 30, 8]),
    ('audio', AMP + '3', 'reset-gpios', [1, 37, 0]),
    ('audio', AMP + '0', 'cirrus,shared-reset', [0]),
    ('audio', AMP + '1', 'VA-supply', [0]),
    ('audio', AMP + '0', 'cirrus,boost-type', [1]),
    ('audio', AMP + '2', 'cirrus,boost-peak-milliamp', [4500]),
    ('audio', AMP + '3', 'cirrus,boost-cap-microfarad', [22]),
    ('audio', AMP + '1', 'cirrus,boost-ind-nanohenry', [500]),
    ('audio', AMP + '0', 'cirrus,asp-sdout-hiz', [0]),
    ('audio', AMP + '0', 'cirrus,subsystem-id', 'unknown'),
    ('audio', AMP + '2', 'cirrus,gpio2-src-select', [1]),
    ('cover', PTP, 'compatible', 'hid-over-i2c'),
    ('cover', PTP, 'interrupts-extended', [1, 5, 2]),
    ('cover', KBD, 'status', 'disabled'),
    ('cover', KBD, 'reg', [0x60]),
    ('cover', KBD, 'post-power-on-delay-ms', [1]),
    ('cover', KBD, 'vdd-supply', [0]),
    ('cover', PM_GPIO + '/panel-reset-state', 'function', 'normal'),
    ('cover', PM_GPIO + '/touch-enable-state', 'power-source', [0]),
    ('cover', PM_GPIO + '/volume-up-state', 'pins', 'gpio3'),
    ('cover', '/gpio-keys/switch-lid', 'linux,input-type', [1]),
    ('cover', SOC + 'pinctrl@3500000/touchpad-bus-sleep-state', 'function', 'qup02'),
    ('cover', SOC + 'pinctrl@3500000/touch-default-state/irq-pins', 'drive-strength', [2]),
    ('storage', UFS, 'lanes-per-direction', [2]),
    ('storage', UFS, 'qcom,ice', [0]),
    ('storage', UFS, 'compatible', 'qcom,ufshc'),
    ('storage', UFS, 'vcc-max-microamp', [900000]),
    ('storage', UFS, 'iommus', [0, 0x300, 1]),
    ('storage', UFS + '/opp-table/opp-100000000', 'opp-hz', [0, 100000000]),
    ('storage', UFS_PHY, 'compatible', 'qcom,sm7150-qmp-ufs-phy'),
    ('storage', UFS_PHY, 'resets', [0, 1]),
    ('storage', SOC + 'crypto@1d90000', 'status', 'disabled'),
    ('storage', SOC + 'crypto@1d90000', 'clocks', [0, 118]),
    ('usb_c', NB7, 'status', 'okay'),
    ('usb_c', NB7, 'onnn,usb-equalization', [0x04040404]),
    ('usb_c', NB7 + '/ports/port@1/endpoint', 'data-lanes', [3, 2, 1, 0]),
    ('usb_c', NB7 + '/ports/port@0/endpoint', 'remote-endpoint', [0]),
    ('usb_c', CC, 'reg', [0x1500, 0x1700]),
    ('usb_c', CC, 'interrupts', [0, 0x15, 0, 1]),
    ('usb_c', CC, 'vdd-vbus-supply', [1]),
    ('usb_c', CC + '/connector', 'power-role', 'source'),
    ('usb_c', CC + '/connector', 'data-role', 'host'),
    ('usb_c', CC + '/connector', 'source-pdos', [1]),
    ('usb_c', CC + '/connector', 'vbus-supply', [1]),
    ('wireless', UART, 'status', 'okay'),
    ('wireless', UART, 'interrupts-extended', [1, 0, 604, 4, 1, 41, 1]),
    ('wireless', UART + '/bluetooth', 'max-speed', [4000000]),
    ('wireless', UART + '/bluetooth', 'vddch0-supply', [0]),
    ('wireless', WIFI, 'status', 'okay'),
    ('wireless', WIFI, 'iommus', [0, 0x240, 0]),
    ('wireless', WIFI, 'interrupts', [0, 414, 4]),
    ('wireless', WIFI, 'memory-region', [0]),
    ('wireless', WIFI, 'vdd-0.8-cx-mx-supply', [0]),
    ('wireless', SOC + 'rsc@18200000/regulators-0/ldo9', 'regulator-min-microvolt', [800000]),
    ('wireless', SOC + 'rsc@18200000/regulators-1/ldo11', 'status', 'okay'),
    ('wireless', SOC + 'pinctrl@3500000/qup-uart3-default-state/tx-pins', 'pins', 'gpio41'),
    ('display_links', DSI0 + '/panel@0', 'reset-gpios', [0, 9, 0]),
    ('display_links', DSI1, 'qcom,master-dsi', []),
    ('display_links', DSI1, 'assigned-clock-parents', [0, 0, 1, 1]),
    ('display_links', DISPLAY + 'phy@ae96400', 'vdds-supply', [0]),
    ('display_links', DSI1 + '/ports/port@1/endpoint', 'data-lanes', [3, 2, 1, 0]),
    ('display_links', SOC + 'rsc@18200000/regulators-0/ldo18', 'regulator-max-microvolt', [3300000]),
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
    ('fuel_gauge', GAUGE + '/fuel-gauge@55', 'power-supplies', [0]),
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
