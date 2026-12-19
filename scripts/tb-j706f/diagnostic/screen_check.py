# SPDX-License-Identifier: GPL-2.0-only
"""Validate the display and input diagnostic's isolated device trees."""
from collections import Counter
import re
import subprocess


def require(condition, message):
    if not condition:
        raise ValueError(message)


def parse(path):
    text = subprocess.check_output(['dtc', '-q', '-I', 'dtb', '-O', 'dts', path], text=True)
    nodes = {}
    stack = []
    for row in text.splitlines():
        line = row.strip()
        if line.endswith(' {'):
            stack.append(line[:-2].rstrip('/'))
            node = '/'.join(stack)
            require(node not in nodes, 'duplicate path')
            nodes[node] = {}
        elif line == '};':
            stack.pop()
        elif stack and line.endswith(';'):
            prop, _, value = line[:-1].partition(' = ')
            nodes['/'.join(stack)][prop] = value
    require(not stack and '' in nodes, 'unbalanced tree')
    return nodes


def check_screen_tree(path, virt):
    nodes = parse(path)

    def enabled(node):
        parts = node.split('/')
        return all(nodes['/'.join(parts[:n])].get('status', '"okay"') in ('"okay"', '"ok"')
                   for n in range(1, len(parts)+1))

    def cells(node, name):
        value = nodes[node][name]
        require(value.startswith('<') and value.endswith('>'), node + '/' + name)
        return [int(x, 0) for x in value[1:-1].split()]

    def matches(node, name, *expected):
        require(enabled(node) and cells(node, name) == list(expected), node + '/' + name)

    def phandle(node):
        require(enabled(node), 'disabled provider ' + node)
        handle, = cells(node, 'phandle')
        return handle

    def compat(node):
        return re.findall(r'"([^"]+)"', nodes[node].get('compatible', ''))

    live = {n for n in nodes if enabled(n)}
    types = Counter(c for n in live for c in compat(n))
    require(not any(k in nodes['/chosen'] for k in
                    ('linux,initrd-start', 'linux,initrd-end', 'bootargs')), 'firmware data')
    banks = [(0x40000000, 0x5000000), (0x48000000, 0x10000000)] if virt else [
        (0x80000000, 0x5000000), (0xa2000000, 0x10000000)]
    require({n for n in live if nodes[n].get('device_type') == '"memory"'} ==
            {f'/memory@{start:x}' for start, size in banks}, 'unexpected memory node')
    for start, size in banks:
        matches(f'/memory@{start:x}', 'reg', 0, start, 0, size)
    log = 0x46000000 if virt else 0xfff40000
    record = f'/reserved-memory/ramoops@{log:x}'
    matches(record, 'reg', 0, log, 0, 0x40000)
    matches(record, 'console-size', 0x40000)
    require(types['ramoops'] == 1 and 'no-map' in nodes[record], 'RAM console')
    if virt:
        require(set(types) == {'linux,dummy-virt', 'arm,armv8', 'arm,psci-1.0', 'arm,psci-0.2',
                               'arm,gic-v3', 'arm,armv8-timer', 'cache', 'ramoops',
                               'fixed-clock', 'arm,pl011', 'arm,primecell', 'simple-framebuffer'},
                'unexpected virtual devices ' + repr(types))
        fb = '/chosen/framebuffer'
        mem = '/reserved-memory/framebuffer@54000000'
        matches(mem, 'reg', 0, 0x54000000, 0, 0x1000000)
        matches(fb, 'memory-region', phandle(mem))
        matches(fb, 'width', 2560)
        matches(fb, 'height', 1600)
        matches(fb, 'stride', 10240)
        require(nodes[fb]['format'] == '"x8r8g8b8"', 'virtual surface format')
        return

    allowed = set('''
        lenovo,tb-j706f qcom,sm7150 arm,armv8-timer arm,gic-v3 arm,psci-1.0
        arm,idle-state domain-idle-state cache fixed-clock operating-points-v2
        arm,mmu-500 ramoops simple-bus syscon qcom,kryo470 qcom,cmd-db qcom,scm
        qcom,scm-sm7150 qcom,rpmh-rsc qcom,bcm-voter qcom,pdc qcom,sdm845-gpi-dma
        qcom,sdm845-refgen-regulator qcom,sc7180-rpmh-clk qcom,smmu-500
        qcom,pm6150-rpmh-regulators qcom,pm6150l-rpmh-regulators qcom,spmi-pmic-arb
        qcom,pm6150l qcom,spmi-pmic qcom,pm6150l-gpio qcom,spmi-gpio
        qcom,geni-se-qup qcom,geni-i2c qcom,mdss-dsi-ctrl
        qcom,dsi-phy-10nm lenovo,j706f-edo-rm69380 raydium,rm69380 goodix,gt7386
    '''.split())
    allowed.update('qcom,sm7150-' + s for s in '''
        aggre1-noc aggre2-noc camnoc-virt compute-noc config-noc dc-noc
        dispcc dpu dsi-ctrl gcc gem-noc gpi-dma mc-virt mdss mmss-noc pdc
        refgen-regulator rpmh-clk rpmhpd smmu-500 system-noc tcsr tlmm
    '''.split())
    require(set(types) == allowed, 'unexpected device set ' + repr(set(types) ^ allowed))
    require(types['qcom,kryo470'] == 8 and types['qcom,geni-i2c'] == 1 and
            types['goodix,gt7386'] == 1 and types['qcom,sm7150-dsi-ctrl'] == 2 and
            types['qcom,dsi-phy-10nm'] == 2 and types['raydium,rm69380'] == 1,
            'unexpected controller count')
    soc = '/soc@0/'
    gcc = soc + 'clock-controller@100000'
    matches(gcc, 'protected-clocks', 15, 35)
    require(soc + 'mailbox@17c00000' not in live and
            soc + 'power-management@c300000' not in live, 'AOSS and mailbox must stay off')
    # Walk each live clock array by provider cell count. Do not confuse a
    # clock ID with another provider's phandle when checking consumers.
    providers = {phandle(n): n for n in live if '#clock-cells' in nodes[n] and
                 'phandle' in nodes[n]}
    for node in live:
        for key in ('clocks', 'assigned-clocks', 'assigned-clock-parents'):
            if key not in nodes[node]:
                continue
            params = cells(node, key)
            if node == soc + 'clock-controller@af00000' and key == 'clocks':
                # The display clock array ends with two absent DisplayPort PLLs.
                require(len(params) == 17 and params[-2:] == [0, 0], 'display clock inputs')
                params = params[:-2]
            while params:
                ref, *params = params
                if not ref and key == 'assigned-clock-parents':
                    continue
                require(ref in providers, 'unavailable clock provider ' + node)
                provider = providers[ref]
                count, = cells(provider, '#clock-cells')
                require(count <= len(params), 'clock arguments ' + node)
                if provider == gcc:
                    require(count == 1 and params[0] not in (15, 35), 'excluded clock ' + node)
                params = params[count:]
    regs = soc + 'rsc@18200000/regulators-'
    supplies = {'0/ldo4': 880000, '0/ldo13': 1904000, '0/ldo18': 3000000,
                '1/ldo3': 1200000, '1/ldo7': 3000000}
    require({n for n in live if n.startswith(regs) and 'regulator-name' in nodes[n]} ==
            {regs + name for name in supplies}, 'unexpected live rails')
    for name, voltage in supplies.items():
        for bound in ('min', 'max'):
            matches(regs + name, f'regulator-{bound}-microvolt', voltage)
    tlmm = phandle(soc + 'pinctrl@3500000')
    pmic = phandle(soc + 'spmi@c440000/pmic@4/gpio@c000')
    mdss = soc + 'display-subsystem@ae00000'
    panel = mdss + '/dsi@ae94000/panel@0'
    matches(panel, 'vddio-supply', phandle(regs+'0/ldo13'))
    matches(panel, 'avdd-supply', phandle(regs+'0/ldo18'))
    matches(panel, 'reset-gpios', pmic, 9, 1)
    matches(mdss, 'iommus', phandle(soc+'iommu@15000000'), 0x800, 0x440)
    for host, phy in [('ae94000', 'ae94400'), ('ae96000', 'ae96400')]:
        matches(mdss+'/dsi@'+host, 'refgen-supply', phandle(soc+'regulator@ff1000'))
        matches(mdss+'/dsi@'+host, 'vdda-supply', phandle(regs+'1/ldo3'))
        matches(mdss+'/phy@'+phy, 'vdds-supply', phandle(regs+'0/ldo4'))
    bus = soc + 'geniqup@ac0000/i2c@a84000'
    ts = bus + '/touchscreen@5d'
    matches(bus, 'clock-frequency', 400000)
    matches(ts, 'reg', 0x5d)
    matches(ts, 'panel', phandle(panel))
    matches(ts, 'reset-gpios', tlmm, 8, 1)
    matches(ts, 'enable-gpios', pmic, 7, 0)
    matches(ts, 'interrupts-extended', tlmm, 9, 2)
    matches(ts, 'avdd-supply', phandle(regs+'1/ldo7'))
    require('wakeup-source' not in nodes[ts], 'wake gestures requested')
    matches('/reserved-memory/framebuffer@9c000000', 'reg', 0, 0x9c000000, 0, 0x1700000)
    matches('/reserved-memory/dfps-data@9d700000', 'reg', 0, 0x9d700000, 0, 0x100000)
    print('PASS display and touch providers, five fixed rails, restricted memory and device set')
