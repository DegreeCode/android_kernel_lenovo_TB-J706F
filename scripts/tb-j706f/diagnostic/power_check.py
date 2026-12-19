# SPDX-License-Identifier: GPL-2.0-only
"""Verify the physical power test by enumerating every permitted node."""
import re
import subprocess

from screen_check import parse, require


def check_power_tree(path, native, pins=False, icc=False, smmu=False, handoff=False,
                     mdp=False, splash=False, kms=False, touch=False, touch_power=False,
                     touch_bias=False, touch_owner=False, touch_sync=False, touch_ao=False,
                     touch_bob=False, touch_rpmh=False, touch_votes=False, touch_inherit=False):
    dt, base = parse(path), parse(native)
    soc = '/soc@0'
    gcc = soc + '/clock-controller@100000'
    pdc = soc + '/interrupt-controller@b220000'
    gic = '/interrupt-controller@17a00000'
    rsc = soc + '/rsc@18200000'
    clk = rsc + '/clock-controller'
    power = rsc + '/power-controller'
    spmi = soc + '/spmi@c440000'
    reserved = '/reserved-memory'
    log = reserved + '/ramoops@fff40000'
    db = reserved + '/aop-cmd-db@85f20000'
    xo = '/clocks/xo-board'
    sleep = '/clocks/sleep-clk'

    def get(node, key, table=dt):
        prop = table[node][key]
        require(prop.startswith('<') and prop.endswith('>'), f'{node}/{key}')
        return [int(x, 0) for x in prop[1:-1].split()]

    def ref(node):
        result, = get(node, 'phandle')
        require(result > 0, node)
        return result

    def same(node, *props):
        for key in props:
            require(dt[node][key] == base[node][key], f'different {node}/{key}')

    allowed = {'', '/chosen', '/cpus', '/psci', '/timer', reserved, log, db, gic, '/clocks',
               xo, sleep, soc, gcc, pdc, rsc, clk, power, power+'/opp-table', spmi}
    allowed |= {f'{power}/opp-table/opp{n}' for n in range(1, 12)}
    types = {'lenovo,tb-j706f-power', 'arm,armv8', 'arm,psci-1.0', 'arm,psci-0.2',
             'arm,gic-v3', 'arm,armv8-timer', 'ramoops', 'cache', 'fixed-clock', 'simple-bus',
             'qcom,cmd-db', 'qcom,sm7150-gcc', 'qcom,sm7150-pdc', 'qcom,pdc', 'qcom,rpmh-rsc',
             'qcom,sm7150-rpmh-clk', 'qcom,sc7180-rpmh-clk', 'qcom,sm7150-rpmhpd',
             'qcom,spmi-pmic-arb', 'qcom,pm6150l', 'qcom,spmi-pmic', 'operating-points-v2',
             'qcom,pm6150-rpmh-regulators', 'qcom,pm6150l-rpmh-regulators'}
    for cpu in range(8):
        node = f'/cpus/cpu@{cpu << 8:x}'
        allowed |= {node, node+'/l2-cache'}
        require(get(node, 'reg') == [0, cpu << 8], node)
    allowed.add('/cpus/cpu@0/l2-cache/l3-cache')
    for start, size in ((0x80000000, 0x5000000), (0xa2000000, 0x10000000)):
        node = f'/memory@{start:x}'
        allowed.add(node)
        require(dt[node]['device_type'] == '"memory"' and
                get(node, 'reg') == [0, start, 0, size], 'RAM bank')
    require(get(log, 'reg') == [0, 0xfff40000, 0, 0x40000] and
            get(log, 'console-size') == [0x40000] and 'no-map' in dt[log], 'console reservation')
    require(get(db, 'reg') == [0, 0x85f20000, 0, 0x20000] and 'no-map' in dt[db], 'command DB')
    require(not dt['/chosen'], 'untrusted initrd or command line')
    require(get(soc, 'ranges') == [0, 0, 0, 0, 0, 0x20000000], 'bus mapping')
    require(get('', 'interrupt-parent') == [ref(gic)] and
            get(pdc, 'interrupt-parent') == [ref(gic)], 'interrupt hierarchy')
    for n in (xo, sleep):
        same(n, 'compatible', 'clock-frequency')
    same(db, 'reg', 'compatible')
    same(pdc, 'reg', 'compatible', 'qcom,pdc-ranges')
    same(gcc, 'reg', 'compatible')
    require(get(gcc, 'clocks') == [ref(clk), 0, ref(clk), 1, ref(sleep)], 'GCC parents')
    require(get(clk, 'clocks') == [ref(xo)], 'RPMh clock source')
    same(clk, 'compatible')
    same(power, 'compatible')
    require(get(power, 'operating-points-v2') == [ref(power+'/opp-table')], 'OPP table')
    for n in range(1, 12):
        same(f'{power}/opp-table/opp{n}', 'opp-level')
    same(rsc, 'compatible', 'reg', 'reg-names', 'interrupts', 'qcom,tcs-offset',
         'qcom,drv-id', 'qcom,tcs-config')
    require('power-domains' not in dt[rsc], 'unexpected idle domain')
    same(spmi, 'compatible', 'reg', 'reg-names', 'interrupt-names', 'qcom,ee', 'qcom,channel')
    require(get(spmi, 'interrupts-extended') == [ref(pdc), 1, 4] and
            get(pdc, 'qcom,pdc-ranges')[:3] == [0, 480, 94], 'SPMI IRQ')
    for sid in (4, 5):
        dev = spmi + f'/pmic@{sid}'
        allowed.add(dev)
        same(dev, 'compatible', 'reg')
        props = {'compatible', 'reg'}
        if pins and sid == 4:
            same(dev, '#address-cells', '#size-cells')
            props.update(('#address-cells', '#size-cells'))
        require(set(dt[dev]) == props, 'unexpected PMIC config')
    require(not touch_bias or touch_power, 'missing touch power profile')
    require(not touch_inherit or touch_votes, 'missing touch votes profile')
    require(not touch_votes or touch_rpmh, 'missing touch RPMh profile')
    require(not touch_rpmh or touch_bob, 'missing shared BOB profile')
    require(not touch_bob or touch_ao, 'missing touch active-only profile')
    require(not touch_ao or touch_sync, 'missing touch sync profile')
    require(not touch_sync or touch_owner, 'missing touch owner profile')
    require(not touch_owner or (touch_power and not touch_bias), 'invalid touch owner profile')
    require(not touch_power or touch, 'missing base touch profile')
    if touch:
        require(pins and not any((icc, smmu, handoff, mdp, splash, kms)),
                'touch observation requires the pins tree only')
        test = 'power' if touch_power else 'identification'
        if touch_bias:
            test = 'bias'
        if touch_owner:
            test = 'sync' if touch_sync else 'owner'
        if touch_ao:
            test = 'bob' if touch_bob else 'ao'
        if touch_rpmh:
            test = 'votes' if touch_votes else 'rpmh'
        if touch_inherit:
            test = 'inherit'
        require(dt['']['model'] == f'"TB-J706F isolated touch {test} test"',
                'wrong touch test model')
        for name, data in dt.items():
            require(not set(data).intersection(('interconnects', 'iommus', 'iommu-map',
                                               'dma-ranges', 'dmas', 'dma-names', 'power-domains',
                                               'assigned-clocks', 'resets', 'wakeup-source')),
                    'unexpected touch consumer in ' + name)
    if pins:
        tlmm = soc + '/pinctrl@3500000'
        pmic = spmi + '/pmic@4/gpio@c000'
        allowed.update((tlmm, pmic))
        types.remove('lenovo,tb-j706f-power')
        profile = 'mdp' if mdp else 'handoff' if handoff else 'smmu' if smmu else 'icc' if icc else 'pins'
        if splash:
            require(mdp, 'missing MDSS base')
            profile = 'kms' if kms else 'splash'
        if touch:
            profile = 'touch-' + (test if touch_power else 'id')
        model = 'lenovo,tb-j706f-' + profile
        types.update((model, 'qcom,sm7150-tlmm',
                      'qcom,pm6150l-gpio', 'qcom,spmi-gpio'))
        compatible = f'"{model}"'
        if touch_inherit:
            types.add('lenovo,tb-j706f-touch-votes')
            compatible += ', "lenovo,tb-j706f-touch-votes"'
        if touch_votes:
            types.add('lenovo,tb-j706f-touch-rpmh')
            compatible += ', "lenovo,tb-j706f-touch-rpmh"'
        if touch_rpmh:
            types.add('lenovo,tb-j706f-touch-bob')
            compatible += ', "lenovo,tb-j706f-touch-bob"'
        require(dt['']['compatible'] == compatible, 'wrong pin profile')
        for node, count in ((pmic, 12), (tlmm, 120)):
            same(node, 'compatible', 'reg', 'gpio-controller', 'interrupt-controller',
                 '#gpio-cells', '#interrupt-cells')
            require(set(dt[node]) == set(base[node]) | {'gpio-reserved-ranges'}, 'pin properties')
            require(get(node, 'gpio-ranges') == [ref(node), 0, 0, count], 'GPIO range')
            require(get(node, 'gpio-reserved-ranges') == [0, count], 'exposed GPIO')
        same(tlmm, 'reg-names', 'interrupts')
        require(get(tlmm, 'wakeup-parent') == [ref(pdc)], 'TLMM wake routing')
        require(get(tlmm, 'interrupts') == [0, 208, 4] and get(pmic, 'reg') == [0xc000],
                'unexpected GPIO hardware')
        for name, data in dt.items():
            require(not any(k.startswith('pinctrl-') or k.endswith('-gpios') or k in
                            ('gpio-hog', 'gpios', 'output-low', 'output-high', 'function', 'pins')
                            for k in data), 'pin consumer or state in '+name)
        print('PASS PM6150L and SM7150 controllers, 132 lines reserved, no pin consumers')
    if icc:
        require(pins, 'missing base pin profile')
        voter = rsc + '/bcm-voter'
        allowed.add(voter)
        types.add('qcom,bcm-voter')
        same(voter, 'compatible')
        require(set(dt[voter]) == {'compatible', 'phandle'}, 'unexpected voter properties')
        fabrics = {
            '1380000': 'mc-virt', '1500000': 'config-noc', '1620000': 'system-noc',
            '1620000/interconnect-0': 'camnoc-virt', '16e0000': 'aggre1-noc',
            '1700000': 'aggre2-noc', '1740000': 'mmss-noc', '80a8000': 'compute-noc',
            '9160000': 'dc-noc', '9680000': 'gem-noc',
        }
        for addr, name in fabrics.items():
            node = soc + '/interconnect@' + addr
            compat = 'qcom,sm7150-' + name
            allowed.add(node)
            types.add(compat)
            same(node, 'compatible', '#interconnect-cells')
            props = {'compatible', '#interconnect-cells', 'qcom,bcm-voters'}
            if name != 'camnoc-virt':
                props.add('reg')
                same(node, 'reg')
            require(dt[node]['compatible'] == f'"{compat}"' and set(dt[node]) == props and
                    get(node, '#interconnect-cells') == [2] and
                    get(node, 'qcom,bcm-voters') == [ref(voter)], 'ICC wiring '+node)
        require(all('interconnects' not in data and 'interconnect-names' not in data
                    for data in dt.values()), 'unexpected interconnect client')
        print('PASS ten SM7150 RPMh fabrics, one shared BCM voter, no clients')
    if smmu or handoff:
        require(icc and smmu != handoff, 'ambiguous SMMU profile')
        kind = 'handoff' if handoff else 'monitor'
        node = soc + '/smmu-' + kind + '@15000000'
        monitor = 'lenovo,tb-j706f-smmu-' + kind
        allowed.add(node)
        types.add(monitor)
        keys = {'compatible', 'reg'}
        if handoff:
            keys.update({'qcom,skip-init', 'dma-coherent', '#global-interrupts'})
            require(dt[node]['qcom,skip-init'] == dt[node]['dma-coherent'] == '' and
                    get(node, '#global-interrupts') == [1], 'handoff contract')
        if mdp:
            require(handoff and get(node, '#iommu-cells') == [2], 'MDSS provider')
            keys.update({'phandle', '#iommu-cells'})
        require(set(dt[node]) == keys and
                dt[node]['compatible'] == f'"{monitor}"' and
                get(node, 'reg') == [0, 0x15000000, 0, 0x1000], 'wrong GR0 monitor')
        iommu = soc + '/iommu@15000000'
        display = soc + '/display-subsystem@ae00000'
        require(get(iommu, 'reg', base) == [0, 0x15000000, 0, 0x100000] and
                get(display, 'iommus', base) == get(iommu, 'phandle', base) + [0x800, 0x440],
                'native SMMU or MDP stream mismatch')
        if mdp:
            allowed.add(display)
            types.add('lenovo,tb-j706f-mdss-handoff')
            props = {'compatible', 'reg', 'iommus'}
            regs = get(display, 'reg', base)
            require(regs == [0, 0xae00000, 0, 0x1000], 'MDSS base')
            if splash:
                props.update({'reg-names', 'memory-region', 'memory-region-names'})
                pixels = reserved + '/framebuffer@9c000000'
                dfps = reserved + '/dfps@9d700000'
                allowed.update((pixels, dfps))
                for area, addr, length in ((pixels, 0x9c000000, 0x1700000),
                                           (dfps, 0x9d700000, 0x100000)):
                    require(set(dt[area]) == {'reg', 'no-map', 'phandle'} and
                            dt[area]['no-map'] == '' and get(area, 'reg') == [0, addr, 0, length],
                            'invalid splash reservation')
                    if kms:
                        native_area = area.replace('/dfps@', '/dfps-data@')
                        require(base[native_area]['no-map'] == '' and
                                get(native_area, 'reg', base) == get(area, 'reg'),
                                'native display reservation mismatch')
                require(get(display, 'memory-region') == [ref(pixels), ref(dfps)] and
                        ref(pixels) != ref(dfps) and
                        dt[display]['memory-region-names'] == '"splash", "dfps"', 'splash references')
                names = '"mdss", "gdsc", "branches", "dsi0", "dsi1", "ctl"'
                require(get(soc+'/clock-controller@af00000', 'reg', base) ==
                        [0, 0xaf00000, 0, 0x20000], 'native DISPCC')
                regs += [0, 0xaf03000, 0, 0x1000, 0, 0xaf02000, 0, 0x1000]
                for addr in (0xae94000, 0xae96000):
                    link = get(display+f'/dsi@{addr:x}', 'reg', base)
                    require(link == [0, addr, 0, 0x400], 'native DSI mismatch')
                    regs += link
                regs += [0, 0xae02000, 0, 0x1000]
                if kms:
                    # SM7150 catalog offsets are relative to MDP, ROW offsets to MDSS.
                    mdp_reg = get(display+'/display-controller@ae01000', 'reg', base)
                    require(mdp_reg[:4] == [0, 0xae01000, 0, 0x8f000], 'native MDP aperture')
                    for name, offset, length in (
                            ('lm0', 0x44000, 0x320), ('lm1', 0x45000, 0x320),
                            ('intf1', 0x6a800, 0x2b8), ('intf2', 0x6b000, 0x2b8),
                            ('pp0', 0x70000, 0xd4), ('pp1', 0x70800, 0xd4)):
                        names += f', "{name}"'
                        regs += [0, mdp_reg[1] + offset, 0, length]
                    bwmon = get(soc+'/pmu@90cd000', 'reg', base)
                    require(bwmon == [0, 0x90cd000, 0, 0x1000], 'native LLCC bandwidth monitor')
                    names += ', "llcc-bwmon"'
                    regs += bwmon
                    # Only VIG0/1 and DMA0/1 can appear on the retained CTL route.
                    for name, offset, length in (
                            ('vig0', 0x4000, 0x1f0), ('vig1', 0x6000, 0x1f0),
                            ('dma0', 0x24000, 0x1f0), ('dma1', 0x26000, 0x1f0),
                            ('qseed0', 0x4a00, 0xa0), ('qseed1', 0x6a00, 0xa0),
                            ('ds-top', 0x60000, 0x1c)):
                        names += f', "{name}"'
                        regs += [0, mdp_reg[1] + offset, 0, length]
                require(dt[display]['reg-names'] == names, 'unexpected register order')
            require(get(display, 'reg') == regs, 'unexpected display register window')
            require(set(dt[display]) == props and
                    dt[display]['compatible'] == '"lenovo,tb-j706f-mdss-handoff"' and
                    get(display, 'iommus') == [ref(node), 0x800, 0x440], 'MDSS stream reference')
            if splash:
                print('PASS splash and DFPS reservations, GDSC, branch, dual DSI and CTL windows')
                if kms:
                    print('PASS LM0/1, DSI INTF1/2, PP0/1 and LLCC bandwidth monitor windows')
                    print('PASS VIG0/1, DMA0/1, QSEED0/1 and destination scaler status windows')
        for n, data in dt.items():
            props = {'iommus', '#iommu-cells', 'iommu-map', 'iommu-addresses', 'iommu-map-mask'}
            if mdp and n == node:
                props.remove('#iommu-cells')
            if mdp and n == display:
                props.remove('iommus')
            require(not set(data).intersection(props), 'unexpected DMA attachment in '+n)
        if mdp:
            print('PASS exactly one MDSS link, native SID and mask, no active display children')
        else:
            print('PASS isolated GR0 page, no IOMMU clients, IRQ or context bank resources')
    parent = rsc + '/regulators-1'
    supply = 'vdd-l7-l11-supply'
    links = set()
    voltages = {'ldo7': 3000000} if touch_owner else {}
    if touch_bob:
        bob = parent + '/bob'
        require(bob in dt and 'phandle' in dt[bob] and supply in dt[parent],
                'missing BOB parent or supply link')
        handle = ref(bob)
        require(handle < 0xffffffff and get(parent, supply) == [handle] and
                sum('phandle' in data and get(n, 'phandle') == [handle] for n, data in dt.items()) == 1,
                'wrong or ambiguous BOB supply')
        children = [n for n in dt if n.startswith(parent + '/')]
        require(all(parent + '/' + name in children and children.index(bob) < children.index(parent + '/' + name)
                    for name in ('ldo7', 'ldo11')), 'BOB must register before L7C and L11C')
        links.add((parent, supply))
        voltages.update(bob=3296000, ldo11=2950000)
    for i, names in enumerate((('ldo4', 'ldo13', 'ldo18'),
                               ('bob', 'ldo3', 'ldo7', 'ldo11') if touch_bob else ('ldo3', 'ldo7'))):
        group = f'{rsc}/regulators-{i}'
        allowed.add(group)
        same(group, 'compatible', 'qcom,pmic-id')
        if touch_bob:
            expected = {'compatible', 'qcom,pmic-id'} | ({supply} if i == 1 else set())
            require(set(dt[group]) == expected, 'unexpected regulator provider property')
        for name in names:
            node = group + '/' + name
            allowed.add(node)
            require(node in dt and 'regulator-name' in dt[node], 'missing regulator ' + name)
            props = {'regulator-name'}
            if name == 'bob':
                require(dt[node]['regulator-name'] == '"vreg_bob"', 'unexpected BOB regulator name')
                props.add('phandle')
            else:
                same(node, 'regulator-name')
            if i == 1 and name in voltages:
                for limit in ('regulator-min-microvolt', 'regulator-max-microvolt'):
                    props.add(limit)
                    require(limit in dt[node], 'missing voltage constraint on ' + name)
                    if name == 'bob':
                        # dtc may print the cell 00 32 4b 00 as two strings.
                        # Validate the actual bytes, including the exact size.
                        raw = subprocess.check_output(['fdtget', '-tbx', path, node, limit], text=True)
                        require(bytes(int(b, 16) for b in raw.split()) == voltages[name].to_bytes(4, 'big'),
                                'unexpected BOB voltage cell')
                        if dt[node][limit].startswith('"'):
                            continue
                    require(get(node, limit) == [voltages[name]], 'unexpected fixed voltage for ' + name)
            require(set(dt[node]) == props, 'unexpected power vote')
    require(set(dt) == allowed, 'unexpected power test nodes '+repr(set(dt) ^ allowed))
    actual = {c for data in dt.values() for c in re.findall(r'"([^"]+)"', data.get('compatible', ''))}
    require(types == actual, 'unexpected devices '+repr(actual ^ types))
    for name, data in dt.items():
        require('status' not in data and 'pinctrl-0' not in data and
                not any(key.endswith('-supply') and (name, key) not in links for key in data),
                'consumer in '+name)
    if touch_bob:
        print('PASS seven regulators, BOB shared by L7C and L11C only, no peripheral consumers')
    else:
        print('PASS provider-only tree, CPU clocks, RPMh DB, 5 regulator descriptions and SPMI IRQ')
