#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the TB-J706F DTB, independent of board hardware."""
import argparse
from functools import lru_cache
from pathlib import Path
import subprocess


def require(condition, message):
    if not condition:
        raise ValueError(message)


@lru_cache(maxsize=None)
def get(path, key, fmt='x'):
    result = subprocess.check_output(['fdtget', '-t', fmt, dtb, path, key], text=True)
    if fmt == 'x':
        return [int(item, 16) for item in result.split()]
    return result.strip()


def children(path):
    return subprocess.check_output(['fdtget', '-l', dtb, path], text=True).splitlines()


def equal(path, key, expected):
    actual = get(path, key, 's' if isinstance(expected, str) else 'x')
    require(actual == expected, f'{path} {key}: got {actual}, expected {expected}')


def enabled(path):
    props = subprocess.check_output(['fdtget', '-p', dtb, path], text=True).splitlines()
    if 'status' in props:
        equal(path, 'status', 'okay')


def linked(path, prop, target):
    equal(path, prop, get(target, 'phandle'))


def memory():
    # Fixed ranges observed on the 6 GiB Wi-Fi model. The firmware's display
    # dump covers both splash and DFPS, and its AOP range includes cmd-db.
    expected = [(0x85700000, 0x600000), (0x85e00000, 0x1ff000),
                (0x85fff000, 0x1000), (0x86000000, 0x200000),
                (0x86200000, 0x2d00000), (0x8ab00000, 0x500000),
                (0x8b000000, 0x8400000), (0x93400000, 0x500000),
                (0x93900000, 0x1e00000), (0x95700000, 0x1e00000),
                (0x97500000, 0x180000), (0x97680000, 0x80000),
                (0x97700000, 0x10000), (0x97710000, 0x5000),
                (0x97715000, 0x2000), (0x9c000000, 0x1800000),
                (0x9e400000, 0x1400000), (0x9f800000, 0x1e00000),
                (0xfff00000, 0x100000)]
    actual = []
    for name in children('/reserved-memory'):
        if name == 'video-iova':
            # This aperture has no physical memory. video() checks its exact contents.
            continue
        path = '/reserved-memory/' + name
        reg = get(path, 'reg')
        require(len(reg) == 4 and not reg[0] and not reg[2] and reg[3], path)
        require(int(name.split('@')[-1], 16) == reg[1], path)
        equal(path, 'no-map', [])
        actual.append((reg[1], reg[1] + reg[3]))
    actual.sort()
    for prev, cur in zip(actual, actual[1:]):
        require(prev[1] <= cur[0], 'overlapping firmware reservations')
    for start, size in expected:
        covered = sum(max(0, min(end, start + size) - max(begin, start))
                      for begin, end in actual)
        require(covered == size, f'incomplete firmware reservation at {start:#x}')
    equal('/reserved-memory/aop-cmd-db@85f20000', 'compatible', 'qcom,cmd-db')
    print(f'PASS {len(actual)} disjoint reservations cover the Lenovo fixed regions')


def fuel_gauge(soc):
    bus = soc + 'geniqup@ac0000/i2c@a8c000'
    child = bus + '/fuel-gauge@55'
    enabled(bus)
    enabled(child)
    equal(bus, 'clock-frequency', [400000])
    equal(bus, 'pinctrl-names', 'default sleep')
    equal(child, 'compatible', 'ti,bq27541')
    equal(child, 'reg', [0x55])
    linked(child, 'power-supplies', soc + 'spmi@c440000/pmic@0/usb-input@1300')
    props = subprocess.check_output(['fdtget', '-p', dtb, child], text=True).splitlines()
    require(set(props) <= {'compatible', 'reg', 'phandle', 'status', 'power-supplies'},
            'unexpected gauge settings')
    for n, (name, func, bias) in enumerate((
            ('qup-i2c9-default-state', 'qup13', 'bias-disable'),
            ('gauge-bus-sleep-state', 'gpio', 'bias-pull-up'))):
        state = soc + 'pinctrl@3500000/' + name
        linked(bus, 'pinctrl-' + str(n), state)
        equal(state, 'function', func)
        equal(state, 'pins', 'gpio46 gpio47')
        equal(state, 'drive-strength', [2])
        equal(state, 'output-disable', [])
        equal(state, bias, [])
    print('PASS BQ27541 on SE9 with both pin states and no pack overrides')


def audio(soc):
    # No amplifier or microphone may probe on the initial development DT.
    gpio = soc + 'pinctrl@3500000'
    gp = get(gpio, 'phandle')[0]
    rail = soc + 'rsc@18200000/regulators-0/ldo'
    i2c = soc + 'geniqup@8c0000/i2c@884000'
    equal(soc + 'remoteproc@62400000', 'status', 'disabled')
    equal(i2c, 'status', 'disabled')
    equal(i2c, 'compatible', 'qcom,geni-i2c')
    equal(i2c, 'clock-frequency', [400000])
    equal(i2c, 'interrupts', [0, 602, 4])
    equal(i2c, 'pinctrl-names', 'default sleep')
    pins = ('qup-i2c1-default', 'amp-irqs', 'amp-reset', 'audio-bus-sleep')
    paths = [f'{gpio}/{name}-state' for name in pins]
    equal(i2c, 'pinctrl-0', [get(path, 'phandle')[0] for path in paths[:3]])
    linked(i2c, 'pinctrl-1', paths[3])
    for idx, (group, bias) in enumerate((
            ('gpio0 gpio1', 'disable'), ('gpio26 gpio68 gpio24 gpio30', 'disable'),
            ('gpio37', 'pull-up'), ('gpio0 gpio1', 'pull-up'))):
        equal(paths[idx], 'function', 'gpio' if idx else 'qup01')
        equal(paths[idx], 'pins', group)
        equal(paths[idx], 'drive-strength', [2])
        equal(paths[idx], 'bias-' + bias, [])
        if idx != 2:
            equal(paths[idx], 'output-disable', [])
    for n, lo, hi in [(10, 1800000, 1800000), (16, 3296000, 3304000)]:
        equal(rail + str(n), 'regulator-min-microvolt', [lo])
        equal(rail + str(n), 'regulator-max-microvolt', [hi])
    mic = i2c + '/audio-codec@35'
    equal(mic, 'compatible', 'lenovo,tb-j706f-ac108')
    equal(mic, 'reg', [0x35])
    equal(mic, 'status', 'disabled')
    linked(mic, 'dvcc-supply', rail + '10')
    linked(mic, 'avcc-supply', rail + '16')
    require(sorted(children(i2c)) == sorted(['audio-codec@35'] +
            [f'amplifier@4{i}' for i in range(4)]), 'unexpected audio I2C client')
    for n, irq in enumerate((26, 68, 24, 30)):
        amp = f'{i2c}/amplifier@4{n}'
        equal(amp, 'status', 'disabled')
        equal(amp, 'compatible', 'cirrus,cs35l41')
        equal(amp, 'reg', [0x40 + n])
        equal(amp, '#sound-dai-cells', [1])
        equal(amp, 'sound-name-prefix', f'SPK{n + 1}')
        equal(amp, 'reset-gpios', [gp, 37, 1])
        equal(amp, 'cirrus,shared-reset', [])
        equal(amp, 'interrupts-extended', [gp, irq, 8])
        linked(amp, 'VA-supply', rail + '10')
        equal(amp, 'cirrus,subsystem-id', 'tb-j706f')
        equal(amp, 'cirrus,boost-type', [0])
        equal(amp, 'cirrus,boost-peak-milliamp', [3000])
        equal(amp, 'cirrus,boost-ind-nanohenry', [1000])
        equal(amp, 'cirrus,boost-cap-microfarad', [15])
        equal(amp, 'cirrus,asp-sdout-hiz', [3])
        equal(amp, 'cirrus,gpio2-output-enable', [])
        equal(amp, 'cirrus,gpio2-src-select', [4])
    print('PASS inactive ADSP, AC108 and 4 CS35L41s with distinct profiles and shared reset')


def cover(soc):
    tlmm = soc + 'pinctrl@3500000'
    px = soc + 'spmi@c440000/pmic@4/gpio@c000'
    gp = get(tlmm, 'phandle')[0]
    gc = get(px, 'phandle')[0]
    i2c2 = soc + 'geniqup@8c0000/i2c@888000'
    i2c9 = soc + 'geniqup@ac0000/i2c@a8c000'
    rpmh = soc + 'rsc@18200000/regulators-'
    supply = rpmh + '0/ldo16'
    equal(supply, 'regulator-min-microvolt', [3296000])
    equal(supply, 'regulator-max-microvolt', [3304000])
    for bus, addr, ctrl, pin in [(i2c2, 0x60, 'touchpad', 4), (i2c9, 0x61, 'keyboard', 5)]:
        endpoint = f'{bus}/hid@{addr:x}'
        enabled(bus)
        enabled(endpoint)
        equal(bus, 'clock-frequency', [400000])
        equal(endpoint, 'compatible', f'lenovo,tb-j706f-{ctrl} hid-over-i2c')
        equal(endpoint, 'reg', [addr])
        equal(endpoint, 'interrupts-extended', [gp, pin, 2])
        equal(endpoint, 'hid-descr-addr', [1])
        equal(endpoint, 'post-power-on-delay-ms', [100])
        equal(endpoint, 'wakeup-source', [])
        linked(endpoint, 'vdd-supply', supply)
    equal(i2c2, 'pinctrl-names', 'default sleep')
    for n, (state, func, bias) in enumerate([
            ('qup-i2c2-default-state', 'qup02', 'bias-disable'),
            ('touchpad-bus-sleep-state', 'gpio', 'bias-pull-up')]):
        node = tlmm + '/' + state
        linked(i2c2, 'pinctrl-' + str(n), node)
        equal(node, 'pins', 'gpio34 gpio35')
        equal(node, 'function', func)
        equal(node, 'drive-strength', [2])
        equal(node, bias, [])
        equal(node, 'output-disable', [])
    lid, up = '/gpio-keys/switch-lid', '/gpio-keys/key-volume-up'
    equal(lid, 'gpios', [gp, 93, 1])
    equal(lid, 'linux,input-type', [5])
    equal(lid, 'linux,code', [0])
    equal(lid, 'wakeup-source', [])
    equal(rpmh + '1/ldo8', 'regulator-always-on', [])
    equal(up, 'gpios', [gc, 2, 1])
    equal(up, 'linux,code', [115])
    equal(up, 'debounce-interval', [15])
    equal(up, 'wakeup-source', [])
    vol, hall = px + '/volume-up-state', tlmm + '/hall-default-state'
    equal('/gpio-keys', 'pinctrl-0', get(vol, 'phandle') + get(hall, 'phandle'))
    equal(hall, 'pins', 'gpio93')
    equal(hall, 'output-disable', [])
    equal(hall, 'bias-disable', [])
    equal(vol, 'pins', 'gpio2')
    equal(vol, 'bias-pull-up', [])
    equal(vol, 'input-enable', [])
    equal(vol, 'power-source', [0])
    panel = soc + 'display-subsystem@ae00000/dsi@ae94000/panel@0'
    reset = px + '/panel-reset-state'
    linked(panel, 'pinctrl-0', reset)
    equal(reset, 'pins', 'gpio9')
    equal(reset, 'function', 'func1')
    equal(reset, 'qcom,drive-strength', [2])
    equal(reset, 'power-source', [1])
    equal(reset, 'output-low', [])
    touch = soc + 'geniqup@ac0000/i2c@a84000/touchscreen@5d'
    enable = px + '/touch-enable-state'
    pins = tlmm + '/touch-default-state'
    equal(touch, 'pinctrl-0', get(pins, 'phandle') + get(enable, 'phandle'))
    equal(touch, 'enable-gpios', [gc, 7, 0])
    equal(enable, 'pins', 'gpio7')
    equal(enable, 'function', 'normal')
    equal(enable, 'power-source', [1])
    equal(enable, 'input-disable', [])
    for state, num in [('reset-pins', 8), ('irq-pins', 9)]:
        sub = pins + '/' + state
        equal(sub, 'pins', f'gpio{num}')
        equal(sub, 'function', 'gpio')
        equal(sub, 'drive-strength', [8])
        equal(sub, 'bias-pull-up', [])
    equal(pins + '/irq-pins', 'output-disable', [])
    print('PASS paired cover controllers, sleep and wake pins, lid, volume, panel and touch power')


def usb_device(soc):
    parent = soc + 'usb@a6f8800'
    controller = parent + '/usb@a600000'
    phy = soc + 'phy@88e2000'
    supplies = soc + 'rsc@18200000/regulators-0/ldo'
    for path in (parent, controller, phy):
        enabled(path)
    equal(controller, 'dr_mode', 'peripheral')
    equal(controller, 'maximum-speed', 'high-speed')
    equal(parent, 'qcom,select-utmi-as-pipe-clk', [])
    linked(controller, 'phys', phy)
    equal(controller, 'phy-names', 'usb2-phy')
    equal(controller, 'iommus', get(soc + 'iommu@15000000', 'phandle') + [0x540, 0])
    equal(phy, 'compatible', 'qcom,sm7150-qusb2-phy qcom,qusb2-v2-phy')
    linked(phy, 'vdd-supply', supplies + '4')
    linked(phy, 'vdda-pll-supply', supplies + '11')
    linked(phy, 'vdda-phy-dpdm-supply', supplies + '17')
    for name, value in [('bias-ctrl-value', 0x22), ('imp-res-offset-value', 8),
                        ('charge-ctrl-value', 3), ('hstx-trim-value', 7),
                        ('preemphasis-level', 3), ('preemphasis-width', 1)]:
        equal(phy, 'qcom,' + name, [value])
    combo = soc + 'phy@88e8000'
    equal(combo, 'status', 'disabled')
    equal(combo, 'compatible', 'qcom,sm7150-qmp-usb3-dp-phy')
    equal(combo, 'reg', [0, 0x088e8000, 0, 0x3000])
    equal(combo, 'clock-names', 'aux ref com_aux usb3_pipe cfg_ahb')
    gcc = get(soc + 'clock-controller@100000', 'phandle')[0]
    equal(combo, 'clocks', [gcc, 135, gcc, 134, gcc, 137, gcc, 138, gcc, 139])
    equal(combo, 'resets', [gcc, 7, gcc, 5])
    equal(combo, 'reset-names', 'phy common')
    linked(combo, 'vdda-phy-supply', soc + 'rsc@18200000/regulators-1/ldo3')
    linked(combo, 'vdda-pll-supply', supplies + '4')
    print('PASS peripheral USB, QUSB2 v2 tuning and inactive USB3 PHY resources')


def usb_c(soc):
    cc = soc + 'spmi@c440000/pmic@0/typec@1500'
    connector = cc + '/connector'
    nb7 = soc + 'geniqup@ac0000/i2c@a8c000/redriver@19'
    combo = soc + 'phy@88e8000'
    dwc = soc + 'usb@a6f8800/usb@a600000'
    for dev in (cc, nb7, combo):
        equal(dev, 'status', 'disabled')
    equal(cc, 'compatible', 'qcom,pm6150-cc-monitor')
    equal(cc, 'reg', [0x1500])
    equal(cc, 'interrupts', [0, 0x15, 2, 1, 0, 0x15, 4, 1, 0, 0x15, 5, 1])
    equal(cc, 'interrupt-names', 'cc-state-change vbus-change attach-detach')
    equal(connector, 'compatible', 'usb-c-connector')
    equal(connector, 'power-role', 'sink')
    equal(connector, 'data-role', 'device')
    equal(connector, 'typec-power-opmode', 'default')
    equal(connector, 'pd-disable', [])
    for dev in (cc, connector):
        props = subprocess.check_output(['fdtget', '-p', dtb, dev], text=True).splitlines()
        require(not set(props) & {'vdd-pdphy-supply', 'vdd-vbus-supply', 'vbus-supply',
                                  'source-pdos', 'sink-pdos', 'try-power-role'},
                'unexpected Type-C negotiation or source power')
    equal(nb7, 'compatible', 'onnn,nb7vpq904m')
    equal(nb7, 'reg', [0x19])
    equal(nb7, 'orientation-switch', [])
    equal(nb7, 'retimer-switch', [])
    equal(nb7, 'onnn,usb-equalization', [0x07040407])
    equal(nb7, 'onnn,power-down-in-safe-mode', [])
    equal(nb7 + '/ports/port@1/endpoint', 'data-lanes', [0, 1, 2, 3])
    equal(combo, 'orientation-switch', [])
    for a, n, b, m in [(dwc, 0, connector, 0), (dwc, 1, combo, 1),
                       (combo, 0, nb7, 1), (nb7, 0, connector, 1)]:
        lhs, rhs = f'{a}/ports/port@{n}/endpoint', f'{b}/ports/port@{m}/endpoint'
        linked(lhs, 'remote-endpoint', rhs)
        linked(rhs, 'remote-endpoint', lhs)
    print('PASS disabled PM6150 CC sink and NB7VPQ904M with ordered lanes and no PD supply')


def geni_dma(soc):
    smmu = soc + 'iommu@15000000'
    enabled(smmu)
    iommu = get(smmu, 'phandle')[0]
    # Only GPI instances 0..3 belong to the application processor.
    for base, stream, wrap_stream, engines in (
            (0x800000, 0x216, 0x203, (2,)),
            (0xa00000, 0x4d6, 0x4c3, (1, 3))):
        dma = soc + f'dma-controller@{base:x}'
        wrapper = soc + f'geniqup@{base + 0xc0000:x}'
        enabled(dma)
        enabled(wrapper)
        equal(dma, 'dma-channel-mask', [0x0f])
        equal(dma, 'dma-channels', [8])
        equal(dma, '#dma-cells', [3])
        equal(dma, 'iommus', [iommu, stream, 0])
        equal(wrapper, 'iommus', [iommu, wrap_stream, 0])
        phandle = get(dma, 'phandle')[0]
        for engine in engines:
            i2c = wrapper + f'/i2c@{base + 0x80000 + 0x4000 * engine:x}'
            enabled(i2c)
            equal(i2c, 'dma-names', 'tx rx')
            equal(i2c, 'dmas', [phandle, 0, engine, 3, phandle, 1, engine, 3])
    print('PASS two GENI DMA providers, four SMMU IDs and three I2C routes')


def cpus(soc):
    # kHz as reported by the original ROW frequency policies (no boost).
    speeds = (
        [300000, 576000, 768000, 1017600, 1248000, 1324800, 1497600, 1612800, 1708800, 1804800],
        [300000, 652800, 806400, 979200, 1094400, 1209600, 1324800, 1555200,
         1708800, 1843200, 1939200, 2169600, 2208000],
    )
    freq = soc + 'cpufreq@18323000'
    enabled(freq)
    equal(freq, 'reg', [0, 0x18323000, 0, 0x1400, 0, 0x18325800, 0, 0x1400])
    clock = get(freq, 'phandle')[0]
    l3 = '/cpus/cpu@0/l2-cache/l3-cache'
    equal(l3, 'cache-level', [3])
    equal(l3, 'cache-unified', [])
    groups = (range(6), range(6, 8))
    require(len([c for c in children('/cpus') if c.startswith('cpu@')]) == 8, 'CPU count')
    for index, group in enumerate(groups):
        table = f'/opp-table-cpu{group.start}'
        equal(table, 'opp-shared', [])
        require(len(children(table)) == len(speeds[index]), 'unexpected CPU OPP count')
        for rate in speeds[index]:
            node = table + '/opp-' + str(rate * 1000)
            enabled(node)
            equal(node, 'opp-hz', [0, rate * 1000])
            peak = get(node, 'opp-peak-kBps')
            require(len(peak) == 2 and all(peak), 'missing DDR or L3 vote')
        for cpu in group:
            path = f'/cpus/cpu@{cpu << 8:x}'
            enabled(path)
            equal(path, 'reg', [0, cpu << 8])
            equal(path, 'enable-method', 'psci')
            equal(path, 'clocks', [clock, index])
            equal(path, 'qcom,freq-domain', [clock, index])
            equal(path, '#cooling-cells', [2])
            linked(path, 'operating-points-v2', table)
            l2 = path + '/l2-cache'
            linked(path, 'next-level-cache', l2)
            equal(l2, 'cache-level', [2])
            equal(l2, 'cache-unified', [])
            linked(l2, 'next-level-cache', l3)
    print('PASS eight PSCI affinities, cache hierarchy and 23 ROW operating points')


def thermals(soc):
    # On each performance core there are two distinct sensing locations.
    names = (
        ('aoss0', 'cpu0', 'cpu1', 'cpu2', 'cpu3', 'cpu4', 'cpu5', 'cpuss0',
         'cpuss1', 'cpu6', 'cpu7', 'cpu8', 'cpu9', 'gpuss0', 'gpuss1'),
        ('aoss1', 'cwlan', 'audio', 'ddr', 'q6-hvx', 'camera', 'mdm-core',
         'mdm-dsp', 'npu', 'video'),
    )
    for bank, zones in enumerate(names):
        addr = 0xc263000 + 0x2000 * bank
        tsens = soc + f'thermal-sensor@{addr:x}'
        enabled(tsens)
        equal(tsens, 'reg', [0, addr, 0, 0x1ff, 0, 0xc222000 + bank * 0x1000, 0, 0x1ff])
        equal(tsens, 'interrupts', [0, 506 + bank, 4, 0, 508 + bank, 4])
        equal(tsens, '#qcom,sensors', [len(zones)])
        for channel, name in enumerate(zones):
            zone = '/thermal-zones/' + name + '-thermal'
            enabled(zone)
            equal(zone, 'thermal-sensors', get(tsens, 'phandle') + [channel])
            trips = zone + '/trips'
            crit = [trips + '/' + n for n in children(trips)
                    if get(trips + '/' + n, 'type', 's') == 'critical']
            require(len(crit) == 1, 'missing critical trip for ' + name)
            equal(crit[0], 'temperature', [110000])
            if not name.startswith('cpu') or name.startswith('cpuss'):
                continue
            cluster = range(6) if channel <= 6 else range(6, 8)
            limits = []
            for core in cluster:
                limits += get(f'/cpus/cpu@{core << 8:x}', 'phandle') + [0xffffffff] * 2
            equal(zone, 'polling-delay-passive', [250])
            for index, temp in enumerate((90000, 95000)):
                trip = trips + '/trip-point' + str(index)
                cooling = zone + '/cooling-maps/map' + str(index)
                equal(trip, 'type', 'passive')
                equal(trip, 'temperature', [temp])
                equal(trip, 'hysteresis', [2000])
                linked(cooling, 'trip', trip)
                equal(cooling, 'cooling-device', limits)
    for pmic, sid, limit in [('pm6150', 0, 115000), ('pm6150l', 4, 125000)]:
        zone = '/thermal-zones/' + pmic + '-thermal'
        alarm = soc + f'spmi@c440000/pmic@{sid}/temp-alarm@2400'
        enabled(alarm)
        linked(zone, 'thermal-sensors', alarm)
        trips = zone + '/trips/'
        values = [get(trips + n, 'temperature') for n in children(trips)
                  if get(trips + n, 'type', 's') == 'critical']
        require(values == [[limit]], 'unexpected PMIC alarm trip on ' + pmic)
    print('PASS 25 TSENS channels, 20 CPU cooling maps and both PMIC alarms')


def video(soc):
    def ref(path):
        return get(path, 'phandle')[0]

    def properties(path):
        return set(subprocess.check_output(['fdtget', '-p', dtb, path], text=True).split())

    def noc(reg):
        return ref(soc + 'interconnect@' + reg)

    dev = soc + 'video-codec@aa00000'
    clk = soc + 'clock-controller@ab00000'
    otp = soc + 'efuse@786018'
    sku = otp + '/video-sku@1'
    pd = soc + 'rsc@18200000/power-controller'
    iova = '/reserved-memory/video-iova'
    memory = '/reserved-memory/venus@93400000'
    equal(otp, 'compatible', 'qcom,sm7150-qfprom qcom,qfprom')
    equal(otp, 'read-only', [])
    equal(otp, 'reg', [0, 0x786018, 0, 4])
    equal(sku, 'reg', [1, 1])
    equal(sku, 'bits', [2, 1])
    equal(clk, 'compatible', 'qcom,sm7150-videocc')
    equal(clk, 'reg', [0, 0xab00000, 0, 0x10000])
    for path in (clk, dev):
        linked(path, 'nvmem-cells', sku)
        equal(path, 'nvmem-cell-names', 'video-sku')
    for path in (otp, clk, dev):
        equal(path, 'status', 'disabled')
    equal(dev, 'compatible', 'qcom,sm7150-venus')
    equal(dev, 'reg', [0, 0xaa00000, 0, 0x100000])
    equal(dev, 'interrupts', [0, 174, 4])
    equal(dev, 'firmware-name', 'qcom/sm7150/lenovo/tb-j706f/venus.mdt')
    equal(memory, 'reg', [0, 0x93400000, 0, 0x500000])
    equal(memory, 'no-map', [])
    equal(dev, 'memory-region', [ref(memory), ref(iova)])
    equal(dev, 'memory-region-names', 'firmware protected')
    require(properties(iova) == {'phandle', 'iommu-addresses'}, 'unexpected physical video memory')
    equal(iova, 'iommu-addresses', [ref(dev), 0, 0, 0, 0x25800000,
                                  ref(dev), 0, 0xe0000000, 0, 0x20000000])
    equal(dev, 'iommus', [ref(soc + 'iommu@15000000'), 0x1080, 0x60])
    equal(dev, 'clock-names', 'core iface bus vcodec0_core vcodec0_bus')
    equal(dev, 'clocks', [x for n in (7, 9, 8, 4, 3) for x in (ref(clk), n)])
    equal(dev, 'power-domain-names', 'venus vcodec0 cx')
    equal(dev, 'power-domains', [ref(clk), 0, ref(clk), 1, ref(pd), 0])
    equal(dev, 'interconnect-names', 'video-mem cpu-cfg')
    equal(dev, 'interconnects', [noc('1740000'), 8, 0, noc('1380000'), 1, 0,
                                noc('9680000'), 0, 0, noc('1500000'), 45, 0])
    equal(dev + '/video-decoder', 'compatible', 'venus-decoder')
    equal(dev + '/video-encoder', 'compatible', 'venus-encoder')
    require(set(children(dev)) == {'video-decoder', 'video-encoder', 'opp-table'},
            'unexpected Venus child or firmware path')
    table = dev + '/opp-table'
    linked(dev, 'operating-points-v2', table)
    require(children(table) == ['opp-200000000'], 'unexpected video rate')
    equal(table + '/opp-200000000', 'opp-hz', [0, 200000000])
    linked(table + '/opp-200000000', 'required-opps', pd + '/opp-table/opp3')
    equal(pd + '/opp-table/opp3', 'opp-level', [64])
    print('PASS inactive single-pipe Venus, 200 MHz, one stream and two IOVA reservations')


def remote(soc):
    gic = get(soc + 'interrupt-controller@17a00000', 'phandle')[0]
    mbox = get(soc + 'mailbox@17c00000', 'phandle')[0]
    rpmh = soc + 'rsc@18200000/'
    xo = get(rpmh + 'clock-controller', 'phandle')[0]
    power = get(rpmh + 'power-controller', 'phandle')[0]
    fw = 'qcom/sm7150/lenovo/tb-j706f/'
    for name, phys, length, wdog, spin, ids, pid, ipcr, label, pd, names in (
            ('adsp', 0x62400000, 0x100, 162, (172, 26), [443, 429], 2,
             (170, 24), 'lpass', [4, 5], 'lcx lmx'),
            ('cdsp', 0x8300000, 0x100000, 578, (576, 6), [94, 432], 5,
             (574, 4), 'cdsp', [0, 8], 'cx mx'),
            ('modem', 0x4080000, 0x100, 266, (451, 14), [435, 428], 1,
             (449, 12), 'modem', [0, 8, 12], 'cx mx mss')):
        dsp = soc + f'remoteproc@{phys:x}'
        smp = '/smp2p-' + name
        glink = dsp + '/glink-edge'
        equal(smp, 'compatible', 'qcom,smp2p')
        equal(smp, 'qcom,smem', ids)
        equal(smp, 'qcom,local-pid', [0])
        equal(smp, 'qcom,remote-pid', [pid])
        equal(smp, 'interrupts', [0, spin[0], 1])
        equal(smp, 'mboxes', [mbox, spin[1]])
        incoming = get(smp + '/slave-kernel', 'phandle')[0]
        outgoing = get(smp + '/master-kernel', 'phandle')[0]
        equal(smp + '/slave-kernel', '#interrupt-cells', [2])
        equal(smp + '/master-kernel', '#qcom,smem-state-cells', [1])
        equal(dsp, 'status', 'disabled')
        unit = 'mpss' if name == 'modem' else name
        equal(dsp, 'compatible', f'qcom,sm7150-{unit}-pas')
        equal(dsp, 'reg', [0, phys, 0, length])
        equal(dsp, 'firmware-name', fw + name + '.mdt')
        irqnames = 'wdog fatal ready handover stop-ack'
        bits = [0, 1, 2, 3]
        if name == 'modem':
            irqnames += ' shutdown-ack'
            bits.append(7)
        equal(dsp, 'interrupt-names', irqnames)
        equal(dsp, 'interrupts-extended', [gic, 0, wdog, 1] +
              [x for b in bits for x in (incoming, b, 1)])
        equal(dsp, 'qcom,smem-states', [outgoing, 0])
        equal(dsp, 'qcom,smem-state-names', 'stop')
        linked(dsp, 'qcom,qmp', soc + 'power-management@c300000')
        equal(dsp, 'clock-names', 'xo')
        equal(dsp, 'clocks', [xo, 0])
        equal(dsp, 'power-domain-names', names)
        equal(dsp, 'power-domains', [x for n in pd for x in (power, n)])
        equal(glink, 'label', label)
        equal(glink, 'qcom,remote-pid', [pid])
        equal(glink, 'interrupts', [0, ipcr[0], 1])
        equal(glink, 'mboxes', [mbox, ipcr[1]])
    apr = soc + 'remoteproc@62400000/glink-edge/apr'
    equal(apr, 'compatible', 'qcom,apr-v2')
    equal(apr, 'qcom,domain', [4])
    equal(apr, 'qcom,glink-channels', 'apr_audio_svc')
    for service, key in [(3, 'core'), (4, 'afe'), (7, 'asm'), (8, 'adm')]:
        equal(apr + f'/service@{service}', 'compatible', 'qcom,q6' + key)
    print('PASS Q6 control, clocks, power domains, watchdog, SMP2P, GLINK and APR')


def graphics_irqs(soc):
    def irqs(lines):
        return [x for n in lines for x in (0, n, 4)]
    gpu = soc + 'gpu@5000000'
    gmu = soc + 'gmu@506a000'
    cc = soc + 'clock-controller@5090000'
    gpucc = get(cc, 'phandle')[0]
    gcc = get(soc + 'clock-controller@100000', 'phandle')[0]
    equal(cc, 'reg', [0, 0x5090000, 0, 0x9000])
    equal(cc, 'status', 'disabled')
    equal(cc, 'compatible', 'qcom,sm7150-gpucc qcom,sc7180-gpucc')
    equal(gmu, 'clocks', [gpucc, 3, gpucc, 6, gcc, 21, gcc, 34])
    equal(gmu, 'power-domains', [gpucc, 0, gpucc, 1])
    gpu_mmu = soc + 'iommu@5040000'
    equal(gpu_mmu, 'clocks', [gpucc, 1, gcc, 34, gcc, 35])
    equal(gpu_mmu, 'clock-names', 'ahb bus iface')
    equal(gpu_mmu, 'power-domains', [gpucc, 0])
    app_mmu = soc + 'iommu@15000000'
    equal(gpu, 'reg', [0, 0x5000000, 0, 0x40000, 0, 0x509e000, 0, 0x1000,
                       0, 0x5061000, 0, 0x800])
    equal(gpu, 'interrupts', irqs([300]))
    equal(gmu, 'reg', [0, 0x506a000, 0, 0x31000, 0, 0xb290000, 0, 0x10000,
                       0, 0xb490000, 0, 0x10000])
    equal(gmu, 'interrupts', irqs([304, 305]))
    equal(gmu, 'interrupt-names', 'hfi gmu')
    equal(gmu, 'clock-names', 'gmu cxo axi memnoc')
    linked(gmu, 'qcom,qmp', soc + 'power-management@c300000')
    equal(gpu_mmu, 'reg', [0, 0x5040000, 0, 0x10000])
    equal(gpu_mmu, '#global-interrupts', [2])
    equal(gpu_mmu, 'interrupts', irqs([229, 231, *range(364, 372)]))
    equal(app_mmu, '#global-interrupts', [1])
    equal(app_mmu, 'interrupts', irqs([65, *range(96, 119), *range(181, 193),
                                       *range(315, 344), *range(398, 414)]))
    print('PASS Adreno and GMU register windows and all 91 SMMU IRQs')


def graphics(soc):
    # The regular bring-up profile has no firmware-bearing ramdisk.
    gpu = soc + 'gpu@5000000'
    gmu = soc + 'gmu@506a000'
    smmu = soc + 'iommu@5040000'
    nvmem = soc + 'efuse@784000/gpu-speed-bin@1a2'
    fw = 'qcom/sm7150/lenovo/tb-j706f/'
    for path in (gpu, gmu, smmu):
        equal(path, 'status', 'disabled')
    equal(smmu, '#iommu-cells', [1])
    equal(gpu, 'iommus', get(smmu, 'phandle') + [0])
    equal(gmu, 'iommus', get(smmu, 'phandle') + [5])
    linked(gpu, 'qcom,gmu', gmu)
    linked(gpu, 'nvmem-cells', nvmem)
    equal(nvmem, 'reg', [0x1a2, 2])
    equal(nvmem, 'bits', [5, 8])
    equal(gpu + '/zap-shader', 'firmware-name', fw + 'a615_zap.mdt')
    linked(gpu + '/zap-shader', 'memory-region', '/reserved-memory/gpu@97715000')
    equal(gmu + '/opp-table/opp-200000000', 'opp-hz', [0, 200000000])
    common = [180, 267, 355, 430, 565]
    rates = [[650, 800, 825], [610], [650, 700], [650, 800], [650, 800, 825]]
    table = gpu + '/opp-table'
    linked(gpu, 'operating-points-v2', table)
    masks = {}
    for child in children(table):
        opp = table + '/' + child
        hi, lo = get(opp, 'opp-hz')
        mask, = get(opp, 'opp-supported-hw')
        require(not hi and 0 < mask < 32 and lo not in masks, 'invalid GPU OPP')
        masks[lo] = mask
    for i, bins in enumerate(rates):
        found = sorted(hz for hz, mask in masks.items() if mask & (1 << i))
        require(found == [mhz * 1000000 for mhz in common + bins], 'GPU speed bin mismatch')
    for addr, name, reserved in [('62400000', 'adsp', 'adsp@95700000'),
                                 ('8300000', 'cdsp', 'cdsp@93900000'),
                                 ('4080000', 'modem', 'mpss@8b000000')]:
        dsp = soc + 'remoteproc@' + addr
        equal(dsp, 'status', 'disabled')
        equal(dsp, 'firmware-name', fw + name + '.mdt')
        linked(dsp, 'memory-region', '/reserved-memory/' + reserved)
    print('PASS five Adreno speed bins, GPU and GMU stream IDs, ZAP and PAS bindings')


def input_power(soc):
    pmic = soc + 'spmi@c440000/pmic@0/'
    aux = soc + 'spmi@c440000/pmic@4/'
    usb = pmic + 'usb-input@1300'
    enabled(usb)
    equal(usb, 'compatible', 'qcom,pm6150-usbin')
    equal(usb, 'reg', [0x1300, 0x1100])
    equal(usb, 'reg-names', 'usbin dcdc')
    equal(usb, 'interrupts', [0, 0x13, 4, 3, 0, 0x13, 6, 1, 0, 0x13, 7, 1])
    equal(usb, 'interrupt-names', 'plugin source-change icl-change')
    equal(pmic + 'typec@1500', 'status', 'disabled')
    equal(pmic + 'usb-vbus-regulator@1100', 'status', 'disabled')
    adc, adc_l = pmic + 'adc@3100', aux + 'adc@3100'
    a, b = get(adc, 'phandle')[0], get(adc_l, 'phandle')[0]
    equal('/iio-hwmon', 'io-channels', [a, 9, b, 0x4d, b, 0x0e])
    equal(aux + 'temp-alarm@2400', 'io-channels', [b, 6])
    equal(adc + '/channel@9', 'label', 'chg_temp')
    for number, label in [(0x4d, 'conn_therm'), (0xe, 'smb_therm')]:
        path = adc_l + f'/channel@{number:x}'
        equal(path, 'reg', [number])
        equal(path, 'label', label)
        equal(path, 'qcom,hw-settle-time', [200])
    equal(adc_l + '/channel@4d', 'qcom,ratiometric', [])
    print('PASS PM6150 USB input status, inactive VBUS source and board temperature channels')


def idle(soc):
    cluster = '/psci/power-domain-cluster'
    linked(soc + 'rsc@18200000', 'power-domains', cluster)
    equal('/psci', 'method', 'smc')
    equal('/cpus/idle-states', 'entry-method', 'psci')
    cpu_times = (((549, 901, 1774), (702, 915, 4001)),
                 ((523, 1244, 2207), (526, 1854, 5555)))
    keys = ('entry-latency-us', 'exit-latency-us', 'min-residency-us')
    for cpu in range(8):
        group = int(cpu >= 6)
        pd = '/psci/power-domain-cpu' + str(cpu)
        linked(f'/cpus/cpu@{cpu << 8:x}', 'power-domains', pd)
        linked(pd, 'power-domains', cluster)
        links = []
        for n, times in enumerate(cpu_times[group]):
            path = f'/cpus/idle-states/cpu-sleep-{group}-{n}'
            links += get(path, 'phandle')
            equal(path, 'arm,psci-suspend-param', [0x40000003 + n])
            equal(path, 'local-timer-stop', [])
            for prop, expected in zip(keys, times):
                equal(path, prop, [expected])
        equal(pd, 'domain-idle-states', links)
    links = []
    for n, (mode, entry, exit_us, residency) in enumerate((
            (4, 2752, 3048, 6118), (0x224, 3638, 4562, 8467), (0xc24, 3263, 6562, 9826))):
        path = '/cpus/domain-idle-states/cluster-sleep-' + str(n)
        links += get(path, 'phandle')
        equal(path, 'arm,psci-suspend-param', [0x41000004 | (mode << 4)])
        for prop, expected in zip(keys, (entry, exit_us, residency)):
            equal(path, prop, [expected])
    equal(cluster, 'domain-idle-states', links)
    print('PASS CPU idle parameters, three ROW cluster states and RPMh domain link')


def wireless(soc):
    # ROW uses SE3 for WCN3990. SE8 is a different, two-wire debug port.
    uart = soc + 'geniqup@8c0000/serial@88c000'
    bt, wifi = uart + '/bluetooth', soc + 'wifi@18800000'
    tlmm = soc + 'pinctrl@3500000'
    pins = tlmm + '/qup-uart3-default-state'
    gic = get(soc + 'interrupt-controller@17a00000', 'phandle')[0]
    for dev in (uart, wifi, soc + 'geniqup@ac0000/serial@a88000'):
        equal(dev, 'status', 'disabled')
    equal(uart, 'compatible', 'qcom,geni-uart')
    equal(uart, 'clocks', get(soc + 'clock-controller@100000', 'phandle') + [65])
    equal(uart, 'interrupts-extended', [gic, 0, 604, 4, *get(tlmm, 'phandle'), 41, 2])
    props = subprocess.check_output(['fdtget', '-p', dtb, uart], text=True).splitlines()
    require('interrupts' not in props, 'duplicate GENI UART interrupts')
    equal(uart, 'pinctrl-names', 'default sleep')
    for index in (0, 1):
        linked(uart, f'pinctrl-{index}', pins)
    for name, gpio, bias in [('cts', 38, 'disable'), ('rts', 39, 'pull-down'),
                             ('tx', 40, 'pull-up'), ('rx', 41, 'disable')]:
        sub = f'{pins}/{name}-pins'
        equal(sub, 'pins', f'gpio{gpio}')
        equal(sub, 'function', 'qup03')
        equal(sub, 'drive-strength', [2])
        equal(sub, 'bias-' + bias, [])
        if name in ('cts', 'rx'):
            equal(sub, 'output-disable', [])
    equal(bt, 'compatible', 'qcom,wcn3990-bt')
    equal(bt, 'max-speed', [3000000])
    equal(wifi, 'compatible', 'qcom,wcn3990-wifi')
    equal(wifi, 'reg', [0, 0x18800000, 0, 0x800000])
    equal(wifi, 'iommus', get(soc + 'iommu@15000000', 'phandle') + [0x240, 1])
    equal(wifi, 'interrupts', [x for n in range(414, 426) for x in (0, n, 4)])
    msa = '/reserved-memory/wlan-msa@97500000'
    linked(wifi, 'memory-region', msa)
    equal(msa, 'reg', [0, 0x97500000, 0, 0x180000])
    equal(msa, 'no-map', [])
    for rail, uv, btp, wlanp in [
            ('0/ldo9', 640000, None, 'vdd-0.8-cx-mx'),
            ('0/ldo10', 1800000, 'vddio', None),
            ('1/ldo1', 1800000, 'vddxo', 'vdd-1.8-xo'),
            ('1/ldo2', 1304000, 'vddrf', 'vdd-1.3-rfa'),
            ('1/ldo10', 3312000, 'vddch0', 'vdd-3.3-ch0'),
            ('1/ldo11', 3312000, None, 'vdd-3.3-ch1')]:
        reg = soc + 'rsc@18200000/regulators-' + rail
        equal(reg, 'status', 'disabled')
        equal(reg, 'regulator-min-microvolt', [uv])
        equal(reg, 'regulator-max-microvolt', [uv])
        if btp:
            linked(bt, btp + '-supply', reg)
        if wlanp:
            linked(wifi, wlanp + '-supply', reg)
    print('PASS WCN3990 SE3, GPIO wake, six rails, 12 Wi-Fi IRQs and isolated MSA')


def display_links(soc):
    display = soc + 'display-subsystem@ae00000/'
    panel = display + 'dsi@ae94000/panel@0'
    rpmh = soc + 'rsc@18200000/regulators-'
    pmic_gpio = get(soc + 'spmi@c440000/pmic@4/gpio@c000', 'phandle')[0]
    equal(panel, 'reset-gpios', [pmic_gpio, 9, 1])
    pll = get(display + 'phy@ae94400', 'phandle')[0]
    for rail, uv in [('0/ldo13', 1904000), ('0/ldo18', 3000000),
                     ('1/ldo3', 1200000), ('0/ldo4', 880000)]:
        for boundary in ('min', 'max'):
            equal(rpmh + rail, f'regulator-{boundary}-microvolt', [uv])
    te = soc + 'pinctrl@3500000/panel-te-state'
    linked(display + 'dsi@ae94000', 'pinctrl-0', te)
    equal(te, 'pins', 'gpio10')
    equal(te, 'function', 'mdp_vsync')
    equal(te, 'output-disable', [])
    linked(panel, 'vddio-supply', rpmh + '0/ldo13')
    linked(panel, 'avdd-supply', rpmh + '0/ldo18')
    equal(panel, 'compatible', 'lenovo,j706f-edo-rm69380 raydium,rm69380')
    for n, base in enumerate(('ae94000', 'ae96000')):
        host = display + 'dsi@' + base
        enabled(host)
        equal(host, 'qcom,sync-dual-dsi', [])
        equal(host, 'qcom,dual-dsi-mode', [])
        props = subprocess.check_output(['fdtget', '-p', dtb, host], text=True).splitlines()
        require(('qcom,master-dsi' in props) == (n == 0), 'incorrect DSI clock master')
        linked(host, 'vdda-supply', rpmh + '1/ldo3')
        phy = display + ('phy@ae96400' if n else 'phy@ae94400')
        enabled(phy)
        linked(phy, 'vdds-supply', rpmh + '0/ldo4')
        equal(host, 'assigned-clock-parents', [pll, 0, pll, 1])
        port = host + '/ports/port@1/endpoint'
        endpoint = f'{panel}/ports/port@{n}/endpoint'
        linked(port, 'remote-endpoint', endpoint)
        linked(endpoint, 'remote-endpoint', port)
        equal(port, 'data-lanes', [0, 1, 2, 3])
    print('PASS EDO reset, four supplies, TE and two bonded DSI hosts with one PLL')


def storage(soc):
    ufs, phy, ice = (soc + n for n in ('ufshc@1d84000', 'phy@1d87000', 'crypto@1d90000'))
    rpmh = soc + 'rsc@18200000/regulators-'
    tlmm = get(soc + 'pinctrl@3500000', 'phandle')[0]
    gcc = get(soc + 'clock-controller@100000', 'phandle')[0]
    xo = get(soc + 'rsc@18200000/clock-controller', 'phandle')[0]
    for part in (ufs, phy, ice):
        enabled(part)
    equal(ufs, 'compatible', 'lenovo,tb-j706f-ufshc qcom,sm7150-ufshc qcom,ufshc jedec,ufs-2.0')
    equal(ufs, 'reg', [0, 0x1d84000, 0, 0x3000])
    equal(ufs, 'interrupts', [0, 265, 4])
    equal(ufs, 'iommus', get(soc + 'iommu@15000000', 'phandle') + [0x300, 0])
    equal(ufs, 'clocks', [gcc, 115, gcc, 6, gcc, 114, gcc, 126, xo, 0, gcc, 125, gcc, 124])
    equal(ufs, 'clock-names', 'core_clk bus_aggr_clk iface_clk core_clk_unipro ref_clk '
          'tx_lane0_sync_clk rx_lane0_sync_clk')
    equal(ufs, 'resets', [gcc, 3])
    equal(ufs, 'power-domains', [gcc, 1])
    equal(ufs, 'vcc-max-microamp', [600000])
    equal(ufs, 'vccq2-max-microamp', [600000])
    linked(ufs, 'qcom,ice', ice)
    linked(ufs, 'phys', phy)
    equal(ice, 'compatible', 'qcom,sm7150-inline-crypto-engine qcom,inline-crypto-engine')
    equal(ice, 'reg', [0, 0x1d90000, 0, 0x8000])
    equal(ice, 'clocks', [gcc, 118])
    equal(phy, 'compatible', 'lenovo,tb-j706f-qmp-ufs-phy qcom,sm7150-qmp-ufs-phy')
    equal(phy, 'reg', [0, 0x1d87000, 0, 0x1000])
    equal(phy, 'clocks', [xo, 0, gcc, 121, gcc, 113])
    equal(phy, 'clock-names', 'ref ref_aux qref')
    equal(phy, 'resets', get(ufs, 'phandle') + [0])
    equal(phy, 'power-domains', [gcc, 1])
    equal(ufs, 'lanes-per-direction', [1])
    equal(ufs, 'reset-gpios', [tlmm, 119, 1])
    linked(ufs, 'vcc-supply', rpmh + '0/ldo19')
    linked(ufs, 'vccq2-supply', rpmh + '0/ldo12')
    linked(phy, 'vdda-phy-supply', rpmh + '0/ldo4')
    linked(phy, 'vdda-pll-supply', rpmh + '1/ldo3')
    opps = ufs + '/opp-table'
    freqs = sorted(get(opps + '/' + n, 'opp-hz')[1] for n in children(opps))
    require(freqs == [50000000, 100000000, 200000000], 'unexpected UFS frequencies')
    for rate in freqs:
        equal(f'{opps}/opp-{rate}', 'opp-hz',
              [0, rate, 0, 0, 0, 0, 0, rate * 3 // 4, 0, 0, 0, 0, 0, 0])
    print('PASS UFS single lane, QMP and ICE links, supplies, resets and UniPro clock ratios')


def board():
    equal('/', 'compatible', 'lenovo,tb-j706f qcom,sm7150')
    equal('/', 'qcom,msm-id', [366, 0])
    equal('/', 'qcom,board-id', [34, 0])
    memory()
    soc = '/soc@0/'
    cpus(soc)
    idle(soc)
    thermals(soc)
    input_power(soc)
    graphics(soc)
    remote(soc)
    video(soc)
    graphics_irqs(soc)
    geni_dma(soc)
    fuel_gauge(soc)
    tlmm = get(soc + 'pinctrl@3500000', 'phandle')[0]
    rpmh = soc + 'rsc@18200000/regulators-'
    ufs = soc + 'ufshc@1d84000'
    phy = soc + 'phy@1d87000'
    usb_device(soc)
    usb_c(soc)
    touch = soc + 'geniqup@ac0000/i2c@a84000/touchscreen@5d'
    display = soc + 'display-subsystem@ae00000/'
    panel = display + 'dsi@ae94000/panel@0'
    for p in (ufs, phy, touch, panel):
        path = ''
        for part in p.strip('/').split('/'):
            path += '/' + part
            enabled(path)
    storage(soc)
    audio(soc)
    cover(soc)
    equal(touch, 'compatible', 'goodix,gt7386')
    equal(touch, 'interrupts-extended', [tlmm, 9, 2])
    linked(touch, 'panel', panel)
    equal(touch, 'wakeup-source', [])
    linked(soc + 'pinctrl@3500000', 'wakeup-parent', soc + 'interrupt-controller@b220000')
    equal(touch, 'reset-gpios', [tlmm, 8, 1])
    linked(touch, 'avdd-supply', rpmh + '1/ldo7')
    equal(touch, 'touchscreen-size-x', [2561])
    equal(touch, 'touchscreen-size-y', [1601])
    display_links(soc)
    wireless(soc)
    print('PASS Pearl board identity, UFS, USB, touch and two four-lane display links')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dtb', type=Path)
    dtb = parser.parse_args().dtb
    board()
