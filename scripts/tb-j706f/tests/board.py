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
    props = subprocess.check_output(['fdtget', '-p', dtb, child], text=True).splitlines()
    require(set(props) <= {'compatible', 'reg', 'phandle', 'status'}, 'unexpected gauge settings')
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
    geni_dma(soc)
    fuel_gauge(soc)
    tlmm = get(soc + 'pinctrl@3500000', 'phandle')[0]
    rpmh = soc + 'rsc@18200000/regulators-'
    ufs = soc + 'ufshc@1d84000'
    phy = soc + 'phy@1d87000'
    usb_device(soc)
    touch = soc + 'geniqup@ac0000/i2c@a84000/touchscreen@5d'
    display = soc + 'display-subsystem@ae00000/'
    panel = display + 'dsi@ae94000/panel@0'
    for p in (ufs, phy, touch, panel):
        path = ''
        for part in p.strip('/').split('/'):
            path += '/' + part
            enabled(path)
    equal(ufs, 'lanes-per-direction', [1])
    equal(ufs, 'reset-gpios', [tlmm, 119, 1])
    linked(ufs, 'vcc-supply', rpmh + '0/ldo19')
    linked(ufs, 'vccq2-supply', rpmh + '0/ldo12')
    linked(phy, 'vdda-phy-supply', rpmh + '0/ldo4')
    linked(phy, 'vdda-pll-supply', rpmh + '1/ldo3')
    opps = ufs + '/opp-table'
    freqs = sorted(get(opps + '/' + n, 'opp-hz')[1] for n in children(opps))
    require(freqs == [50000000, 100000000, 200000000], 'unexpected UFS frequencies')
    equal(touch, 'compatible', 'goodix,gt7386')
    equal(touch, 'interrupts-extended', [tlmm, 9, 2])
    linked(touch, 'panel', panel)
    equal(touch, 'wakeup-source', [])
    linked(soc + 'pinctrl@3500000', 'wakeup-parent', soc + 'interrupt-controller@b220000')
    equal(touch, 'reset-gpios', [tlmm, 8, 1])
    linked(touch, 'avdd-supply', rpmh + '1/ldo7')
    equal(touch, 'touchscreen-size-x', [2561])
    equal(touch, 'touchscreen-size-y', [1601])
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
        port = host + '/ports/port@1/endpoint'
        endpoint = f'{panel}/ports/port@{n}/endpoint'
        linked(port, 'remote-endpoint', endpoint)
        linked(endpoint, 'remote-endpoint', port)
        equal(port, 'data-lanes', [0, 1, 2, 3])
    print('PASS Pearl board identity, UFS, USB, touch and two four-lane display links')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dtb', type=Path)
    dtb = parser.parse_args().dtb
    board()
