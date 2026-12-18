#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the TB-J706F DTB, independent of board hardware."""
import argparse
from pathlib import Path
import subprocess


def require(condition, message):
    if not condition:
        raise ValueError(message)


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


def board():
    equal('/', 'compatible', 'lenovo,tb-j706f qcom,sm7150')
    equal('/', 'qcom,msm-id', [366, 0])
    equal('/', 'qcom,board-id', [34, 0])
    require(len([c for c in children('/cpus') if c.startswith('cpu@')]) == 8, 'CPU count')
    memory()
    soc = '/soc@0/'
    fuel_gauge(soc)
    tlmm = get(soc + 'pinctrl@3500000', 'phandle')[0]
    rpmh = soc + 'rsc@18200000/regulators-'
    ufs = soc + 'ufshc@1d84000'
    phy = soc + 'phy@1d87000'
    usb = soc + 'usb@a6f8800/usb@a600000'
    touch = soc + 'geniqup@ac0000/i2c@a84000/touchscreen@5d'
    display = soc + 'display-subsystem@ae00000/'
    panel = display + 'dsi@ae94000/panel@0'
    for p in (ufs, phy, usb, soc + 'phy@88e2000', touch, panel):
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
    equal(usb, 'dr_mode', 'peripheral')
    equal(usb, 'maximum-speed', 'high-speed')
    equal(touch, 'compatible', 'goodix,gt7386')
    equal(touch, 'interrupts-extended', [tlmm, 9, 2])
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
