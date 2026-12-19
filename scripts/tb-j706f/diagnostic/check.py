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


def c_source(source):
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', source.read_text(), flags=re.S)


# ARM64 inlines register stores. They can be invisible to llvm-nm.
MMIO_WRITE = re.compile(r'writes?[bwlq]|iowrite|memcpy_toio|memset_io|regmap_(write|update)')


def check_mmio(source, readonly_map=False, allowed=(), offsets=None):
    code = c_source(source)
    for name, value in (offsets or {}).items():
        require(re.findall(r'^#define\s+' + name + r'\s+(.+)$', code, re.M) == [value],
                'unexpected register offset for ' + name)
    # Remove each approved writable mapping or store exactly once. Fail if
    # the remaining code can map a writable page or issue an MMIO store.
    compact = re.sub(r'\s+', '', code)
    for access in allowed:
        snippet = re.sub(r'\s+', '', access)
        require(compact.count(snippet) == 1, 'unexpected access in ' + source.name +
                ', expected ' + access)
        compact = compact.replace(snippet, ' ')
    calls = re.findall(r'\b(\w+)\(', compact)
    require([fn for fn in calls if 'ioremap' in fn] == (['__ioremap_prot'] if readonly_map else []),
            'unexpected MMIO mapping in ' + source.name)
    if readonly_map:
        require(re.search(r'\bpgprot_t\s+prot\s*=\s*pgprot_device\s*\(\s*PAGE_KERNEL_RO\s*\)', code)
                and all(bit in code for bit in ('PTE_RDONLY', 'PTE_WRITE', 'PTE_USER'))
                and re.search(r'\b__ioremap_prot\s*\([^;]*,\s*prot\s*\)', code),
                'missing read-only device protection in ' + source.name)
    require(not any(MMIO_WRITE.search(fn) for fn in calls), 'MMIO write in ' + source.name)
    # Only CTL0 needs readbacks through a writable register mapping.
    compact = re.sub(r'readl\(k->ctl(?:\+[\w*+\[\]]+)?\)', '', compact)
    require(not re.search(r'(?:->|\.)(?:master|ctl|front)\b', compact),
            'extra writable device access in ' + source.name)


def check_kms_mmio(source):
    # CTL0 is the only writable mapping here. LM, PP, INTF status and
    # the source windows use row_map() with read-only device protection.
    mapping = '''
        if (k->fixture) {
            k->ctl = (__force void __iomem *)ctl;
            for (i = 0; i < ARRAY_SIZE(k->lm); i++)
                k->lm[i].base = (__force void __iomem *)lm[i];
        } else {
            res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "ctl");
            if (!res || res->start != 0xae02000 || resource_size(res) != SZ_4K)
                return -EINVAL;
            k->ctl = devm_ioremap(dev, res->start, 0x1e0);
            if (!k->ctl)
                return -ENOMEM;
            for (i = 0; i < ARRAY_SIZE(k->lm); i++) {
                ret = row_map(pdev, i ? "lm1" : "lm0", 0xae45000 + i * 0x1000,
                              0x320, &k->lm[i].base);
                if (ret)
                    return ret;
            }
        }
    '''
    check_mmio(source, readonly_map=True,
               allowed=(mapping, 'struct row_lm { const void __iomem *base;',
                        'struct row_lm lm[2];', 'u32 saved[ARRAY_SIZE(stages)][6];',
                        'static const u32 stages[] = { 0xc8, 0xe0, 0xf8, 0x110 };'),
               offsets={'CTL_FLUSH': '0x018', 'CTL_START': '0x01c', 'LM_OP': '0x000',
                        'ROW_HEIGHT': '1600', 'ROW_FRAMES': '32'})
    code = c_source(source)
    require(set(re.findall(r'DRM_IOCTL_DEF_DRV\(([^)]+)\)', code)) ==
            {'J706F_ADVANCE, row_advance, DRM_MASTER', 'J706F_STATUS, row_status, DRM_MASTER'} and
            '#define DRM_IOCTL_J706F_ADVANCE DRM_IOW(DRM_COMMAND_BASE + 1, __u32)' in code,
            'unexpected private KMS ioctl')


def check_pixel_mmio(source):
    # Match every use of the WC pointer, including reads and fixture cleanup.
    # The only write is a single page within the verified scanout interval.
    ready = '''
        if (!k->source.valid || k->source.pitch != ROW_PITCH ||
            (k->source.offset & (PAGE_SIZE - 1)) ||
            k->source.offset > ROW_SPLASH_SIZE - ROW_FRAME_BYTES)
            return -ERANGE;
        ret = row_source_check(k->pdev, &k->source);
        if (ret)
            return ret;
        return j706f_mdp_identity(k->pdev);
    '''
    mapping = '''
        if (k->front || k->saved)
            return -EBUSY;
        ret = row_pixels_ready(k);
        if (ret)
            return ret;
        addr = ROW_SPLASH_BASE + k->source.offset;
        if (k->fixture) {
            void *ram = kvzalloc(ROW_FRAME_BYTES, GFP_KERNEL);
            k->front = (__force void __iomem *)ram;
        } else {
            if (!devm_request_mem_region(dev, addr, ROW_FRAME_BYTES, dev_name(dev)))
                return -EBUSY;
            k->front = devm_ioremap_wc(dev, addr, ROW_FRAME_BYTES);
        }
        if (!k->front)
            return -ENOMEM;
    '''
    release = '''
        if (k->fixture && k->front)
            kvfree_sensitive((__force void *)k->front, ROW_FRAME_BYTES);
        k->front = NULL;
    '''
    page_loop = '''
        for (off = 0; off < ROW_FRAME_BYTES; off += PAGE_SIZE) {
    '''
    backup = '''
        memcpy_fromio(k->saved, k->front, ROW_FRAME_BYTES);
        mb();
    ''' + page_loop + '''
        memcpy_fromio(k->bounce, k->front + off, PAGE_SIZE);
    '''
    update = '''
        memcpy_fromio(verify, k->front + off, PAGE_SIZE);
        if (memcmp(verify, last, PAGE_SIZE))
            return -ESTALE;
        if (same)
            continue;
        k->frame_dirty = true;
        k->pattern = true;
        memcpy_toio(k->front + off, page, PAGE_SIZE);
        mb();
        memcpy_fromio(verify, k->front + off, PAGE_SIZE);
        if (memcmp(verify, page, PAGE_SIZE))
            return -EIO;
    '''
    check_mmio(source, allowed=(ready, mapping, release, 'if (!k->front || !k->saved',
                                'if (!k->saved_valid || !k->front', backup, page_loop, update))


def check_frame_mmio(source):
    # Clearing START and FLUSH is an acknowledgment in fixture RAM only.
    kick = '''
        wmb();
        writel(bits, k->ctl + CTL_FLUSH);
        writel(1, k->ctl + CTL_START);
        if (k->fixture) {
            writel(0, k->ctl + CTL_START);
            writel(0, k->ctl + CTL_FLUSH);
        }
    '''
    check_mmio(source, allowed=('u32 bits = BIT(17) | (k->mask << 6);',
                                'writel(1, k->ctl + CTL_PREPARE);', kick),
               offsets={'CTL_PREPARE': '0x0d0'})


def check_refresh_mmio(source):
    # devm_ioremap works at page granularity. Pin the actual store sites to
    # INTF1 SYNC_CONFIG_VSYNC (+0x288) and AUTOREFRESH_CONFIG (+0x2b4).
    mapping = '''
        res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "intf1");
        if (!res || res->start != 0xae6b800 || resource_size(res) != 0x2b8)
            return -EINVAL;
        k->master = devm_ioremap(dev, res->start + 0x288, 0x30);
        return k->master ? 0 : -ENOMEM;
    '''
    stores = '''
        else if (automatic)
            writel(value, k->master + 0x2c);
        else
            writel(value, k->master);
    '''
    check_mmio(source, allowed=(mapping, stores, '(!k->fixture && !k->master)'))


def touch_blocks(source, option):
    # Include nested profile selections so an inner #endif cannot hide
    # a provider's remaining register accesses from the source checks.
    depth = 0
    lines = []
    for line in c_source(source).splitlines():
        if not depth:
            if line.strip() == '#ifdef CONFIG_TB_J706F_TOUCH_' + option + '_RAM':
                depth = 1
            continue
        if re.match(r'^\s*#\s*if(?:def|ndef)?\b', line):
            depth += 1
        elif re.match(r'^\s*#\s*endif\b', line):
            depth -= 1
        if depth:
            lines.append(line)
    require(not depth and lines, 'missing touch provider section in ' + source.name)
    return '\n'.join(lines)


def check_touch_bias_pins(source):
    # Permit only the reserved GPIO6/7 pull field and restoration of the
    # exact saved word. A separate live safety check precedes each pad.
    code = touch_blocks(source, 'BIAS')
    compact = re.sub(r'\s+', '', code)
    checks = (
        'of_machine_is_compatible("lenovo,tb-j706f-touch-bias")',
        'g->ctl_reg!=i*0x1000',
        'conststructmsm_pingroup*g=&pctrl->soc->groups[6+i];',
        'target.ctl[i]&=~GENMASK(1,0);',
        'if(saved.info.reserved!=3||saved.info.irq_free!=3||saved.info.irq_quiet!=3)return-EBUSY;',
        'if(saved.info.pull[0]!=1&&saved.info.pull[0]!=3)return-EPERM;',
        'if((saved.ctl[i]&GENMASK(9,0))!=saved.info.pull[0]||!(saved.io[i]&BIT(0)))return-EPERM;',
        'for(i=0;i<2;i++){if(!safe(ctx))return-EACCES;ret=j706f_bias_one(pctrl,&saved,i,result);',
        'if(memcmp(&live,saved,sizeof(live))){ret=-ESTALE;gotoout;}msm_writel_ctl(target.ctl[i],pctrl,g);',
        'if(!check){r->released|=BIT(i);if(!ret&&high)r->high|=BIT(i);'
        'msm_writel_ctl(saved->ctl[i],pctrl,g);}',
        'r->exact=!check&&!memcmp(&live,saved,sizeof(live));',
    )
    for guard in checks:
        require(compact.count(guard) == 1, 'unexpected TLMM bias operation ' + guard)
    require(compact.count('target.ctl[') == 2 and compact.count('j706f_bias_one(') == 2,
            'additional TLMM target or write path')
    # Scan everything except those two validated stores for additional writes.
    code, stores = re.subn(r'\bmsm_writel_ctl\([^;]+\);', '', code)
    require(stores == 2, 'unexpected TLMM store count')
    return code


def check_bias_providers(root):
    # The isolated tree has no OPP or voltage consumers. Never create
    # a vote to replace a missing owner or to test whether a rail is on.
    rail = touch_blocks(root/'drivers/regulator/qcom-rpmh-regulator.c', 'BIAS')
    cx = touch_blocks(root/'drivers/pmdomain/qcom/rpmhpd.c', 'BIAS')
    permitted = {
        'rail': {'regulator_get_optional', 'regulator_get_drvdata', 'regulator_put',
                 'regulator_is_enabled', 'regulator_get_voltage', 'regulator_enable',
                 'regulator_disable', 'regulator_desc_list_voltage_linear_range'},
        'cx': {'pm_runtime_active', 'pm_runtime_enabled', 'pm_runtime_get_if_in_use',
               'pm_runtime_put_noidle', 'pm_genpd_add_device', 'pm_genpd_remove_device'},
    }
    for name, code in (('rail', rail), ('cx', cx)):
        calls = re.findall(r'\b(\w+)\s*\(', code)
        power = {fn for fn in calls if re.search(r'regulator_|pm_runtime_|pm_genpd_|pm_domain_|'
                                                r'pm_opp_|rpmh|icc_|clk_|spmi_|regmap_', fn)}
        require(power == permitted[name], 'unexpected ' + name + ' operations ' +
                repr(power ^ permitted[name]))
        require(not any(MMIO_WRITE.search(fn) or 'ioremap' in fn for fn in calls),
                'direct access in touch ' + name + ' provider')
    require('!r->eligible || !j706f_rail_owner(r, 1)' in rail and
            '!s->owner || pm_runtime_get_if_in_use(owner) != 1' in cx,
            'missing Linux ownership guard')


def check_sync_cycle(code):
    # Follow transfer() at its call site, between opening the providers
    # and closing them in reverse order.
    transfer = re.search(r'^static int __init transfer\([^;]+?\)\s*\{(.*?)^\}', code, re.M | re.S)
    require(transfer and code.count('transfer(t, fixture)') == 1,
            'missing synchronized power transfer')
    path = code.replace(transfer[0], '').replace('transfer(t, fixture)', transfer[1])
    require(re.search(r'if \(providers_ok && \(fixture \? of_machine_is_compatible\("linux,dummy-virt"\) :'
                      r'\s*of_machine_is_compatible\("lenovo,tb-j706f-touch-sync"\)\)\)'
                      r'\s*ret = sync_run\(&t, fixture\);', path),
            'missing touch sync machine check')
    # Each tuple is users, regulator commands, ARC commands, sync mask and
    # exact restoration. Joining and passing the handle add no commands.
    samples = re.findall(r'!matches\(&?t, ([\d, ]+)\)', path)
    require([tuple(map(int, values.split(','))) for values in samples] == [
        (0, 0, 0, 0, 0), (1, 2, 6, 0, 0), (1, 2, 18, 15, 0),
        (2, 2, 18, 15, 0), (1, 2, 18, 15, 0), (0, 3, 24, 15, 0), (0, 3, 24, 0, 1),
    ] and len(re.findall(r'\bsample\(&?t\);', path)) == 7,
            'unexpected synchronization or handoff snapshot')
    require('c->cx_max != 6 || c->mx_max != (fixture ? 6 : 4)' in path and
            'c->cx_target != 3 || c->mx_target != 3 || c->mx_level != 64' in path and
            'c->synced == synced && c->exact == exact' in path and
            all(f'c->{key} == base->{key}' in path for key in
                ('cx_max', 'mx_max', 'cx_target', 'mx_target', 'mx_level')),
            'missing synchronization or selector stability checks')
    return path


def check_ao_clock(root, refs, bob=False):
    # This profile checks CCF's parent, cached rate and existing references.
    # The only clock handles acquired here are lookup references.
    code = touch_blocks(root/'drivers/clk/qcom/gcc-sm7150.c', 'AO')
    reads = {'__clk_get_enable_count', '__clk_get_hw', 'clk_hw_get_dev', 'clk_hw_get_flags',
             'clk_hw_get_parent', 'clk_hw_get_parent_by_index', 'clk_hw_get_rate', 'clk_put',
             'of_clk_get_from_provider'}
    calls = set(re.findall(r'\b(\w+)\s*\(', code))
    profile = 'touch-bob' if bob else 'touch-ao'
    require({fn for fn in calls if 'clk_' in fn} == reads and
            f'of_machine_is_compatible("lenovo,tb-j706f-{profile}")' in code and
            'hz != 19200000' in code and 'CLK_IS_CRITICAL' in code and
            '__clk_get_enable_count(clk) < min_refs' in code and
            'clk_hw_get_parent(hw) != src' in code,
            'missing active-only reference or clock source check')
    existing = {'clk_alpha_pll_fixed_fabia_ops', 'clk_alpha_pll_postdiv_fabia_ops',
                'clk_alpha_pll_regs', 'clk_branch2_ops', 'clk_rcg2_ops'}
    require(reads <= refs and {fn for fn in refs if 'clk_' in fn} <= reads | existing,
            'unexpected GCC clock dependencies')
    require(not any(MMIO_WRITE.search(fn) or re.search(
        r'ioremap|iomap|memremap|regmap_|rpmh|mbox_|mailbox|tcs_|rsc_send|submit|write|spmi_|'
        r'i2c_|geni_|gpio|pinctrl|regulator_|request_irq|reset_control|icc_|scm_|dma_',
        fn) for fn in calls | refs), 'direct hardware access in active-only clock check')


def check_ao_cycle(code):
    transfer = re.search(r'^static int __init transfer\([^;]+?\)\s*\{(.*?)^\}', code, re.M | re.S)
    require(transfer and code.count('transfer(t)') == 1, 'missing active-only transfer')
    path = code.replace(transfer[0], '').replace('transfer(t)', transfer[1])
    # Keep the floor check on both sides of normal-client cleanup. The
    # final sample belongs to the separate failure-only abort branch.
    calls = re.findall(r'\b(?:j706f_owner_(?!\w+_status)(\w+)\(|'
                       r'(sample)\(&?t\)|'
                       r'(check_bus)\((?:t->)?fixture, &hz, &branches\))', path)
    require([''.join(call) for call in calls] == [
        'rail_open', 'cx_open', 'sample', 'rail_parent', 'check_bus', 'ao_get', 'sample',
        'rail_get', 'cx_get', 'sample', 'cx_sync', 'sample', 'rail_join', 'sample',
        'rail_handoff', 'sample', 'cx_put', 'rail_put', 'sample', 'ao_safe', 'rail_parent',
        'cx_close', 'rail_close', 'sample', 'ao_safe', 'check_bus', 'ao_abort', 'sample',
    ], 'unexpected active-only ownership sequence')
    snapshots = re.findall(r'!matches\(&?t, ([\d, ]+)\)', path)
    require([tuple(map(int, values.split(','))) for values in snapshots] == [
        (0, 0, 0, 0, 0), (0, 0, 6, 0, 0), (1, 2, 12, 0, 0), (1, 2, 24, 15, 0),
        (2, 2, 24, 15, 0), (1, 2, 24, 15, 0), (0, 3, 30, 15, 0), (0, 3, 30, 15, 1),
    ], 'unexpected active-only snapshots')
    require(re.search(r'if \(providers_ok && \(fixture \? of_machine_is_compatible\("linux,dummy-virt"\) :'
                      r'\s*of_machine_is_compatible\("lenovo,tb-j706f-touch-ao"\)\)\)'
                      r'\s*ret = ao_run\(&t\);', code) and
            re.search(r'if \(ret && t.step != BOARD\)\s*\{\s*int clean = j706f_owner_ao_abort\(\);',
                      code), 'missing machine or failure-only abort check')
    require(code.count('shared != !t->fixture || dummy != 1') == 2,
            'missing shared supply check')


def check_retained_floor(code):
    require(re.search(r'if \(!ret\)\s*msleep\(250\);\s*sample\(&t\);', code),
            'missing retained floor observation interval')
    require(code.count('j706f_ao_clock(') == 1 and
            re.search(r'if \(fixture\)\s*\{\s*\*hz = 19200000;\s*\*branches = 3;\s*\} else \{\s*'
                      r'ret = j706f_ao_clock\(hz, branches\);\s*\}', code) and
            '*hz == 19200000 && *branches == 3' in code,
            'unexpected clock fixture or physical CCF check')
    require('c->cx_max == 6 && c->mx_max == (t->fixture ? 6 : 4)' in code and
            'target = t->fixture ? 3 : 2;' in code and
            'c->cx_target == target && c->mx_target == target' in code and
            'c->mx_level == (t->fixture ? 64 : 192)' in code and
            'c->ao_users == !!arc && c->ao_level == (arc ? 64 : 0)' in code and
            'c->retained == (arc == 30)' in code,
            'missing active-only floor check')


def check_bob_cycle(code):
    require(re.search(r'if \(providers_ok && \(fixture \? of_machine_is_compatible\("linux,dummy-virt"\) :'
                      r'\s*of_machine_is_compatible\("lenovo,tb-j706f-touch-bob"\)\)\)'
                      r'\s*ret = bob_run\(&t\);', code) and
            re.search(r'if \(ret && t.step >= OPEN_CX\)\s*\{\s*int clean = j706f_owner_ao_abort\(\);',
                      code), 'missing BOB machine or abort guard')
    # Expand the two fixed orders at the call sites. Each operation must
    # match a supply snapshot and a separate active-only domain snapshot.
    transfer = re.search(r'^static int __init transfer\([^;]+?\)\s*\{(.*?)^\}', code, re.M | re.S)
    cycle = re.search(r'^static int __init cycle\([^;]+?\)\s*\{(.*?)^\}', code, re.M | re.S)
    require(transfer and cycle and code.count('transfer(t)') == 1 and
            re.findall(r'\bcycle\(t, (\w+)\)', code) == ['false', 'true'] and
            'first = reverse ? 11 : 7;' in cycle[1] and 'second = reverse ? 7 : 11;' in cycle[1],
            'unexpected shared LDO orders')
    path = code.replace(transfer[0], '').replace('transfer(t)', transfer[1]).replace(cycle[0], '')
    for value, other in (('false', 'true'), ('true', 'false')):
        body = re.sub(r'reverse \? (\d+) : (\d+)', r'\1' if value == 'true' else r'\2', cycle[1])
        path = path.replace(f'cycle(t, {value})', body.replace('!reverse', other).replace('reverse', value))
    calls = re.findall(r'\b(?:j706f_(?:owner_|bob_)(?!\w*status)(\w+)\((first|second)?|'
                       r'(sample)\(&?t\)|'
                       r'(check_bus)\((?:t->)?fixture, &hz, &branches\))', path)
    order = ['enablefirst', 'sample', 'enablesecond', 'sample',
             'disablefirst', 'sample', 'disablesecond', 'sample']
    require([''.join(call) for call in calls] == [
        'check_bus', 'open', 'cx_open', 'sample', 'ao_get', 'sample', 'defaults', 'sample',
        'cx_get', 'sample', 'cx_sync', 'sample', *order, *order, 'cx_put', 'sample', 'ao_safe',
        'cx_close', 'close', 'sample', 'ao_safe', 'check_bus', 'ao_abort', 'sample',
    ], 'unexpected shared LDO operation or cleanup')
    domains = re.findall(r'!domain_ok\(&?t, ([\d, ]+)\)', path)
    require(domains == ['0, 0, 0', '6, 0, 0', '6, 0, 0', '12, 0, 0'] +
            ['24, 15, 0'] * 9 + ['30, 15, 0', '30, 15, 1'], 'unexpected domain snapshots')
    supplies = re.findall(r'!supply_ok\(&?t, ([\w, ]+)\)', path)
    require(supplies == ['false, false, 0, false, false'] * 2 + ['false, false, 0, true, false'] * 3 + [
        'true, false, 5, true, false', 'true, true, 8, true, false',
        'false, true, 9, true, false', 'false, false, 11, true, false',
        'false, true, 13, true, false', 'true, true, 14, true, false',
        'true, false, 15, true, false', 'false, false, 17, true, false',
        'false, false, 17, true, false', 'false, false, 17, true, true',
    ], 'unexpected BOB users, commands or restoration')
    require('b->users == (u32)l7 + l11 && b->l7 == l7 && b->l11 == l11' in code and
            'b->commands == words && b->exact == closed' in code and
            all(f'b->{field} == (defaults ? {value} : 0)' in code for field, value in
                (('defaults', 6), ('mv', 3296), ('sleep', 2), ('wake', 6), ('active', 6))),
            'missing BOB state or policy check')


def check_bob_driver(source, code):
    # The BOB implementation replaces the earlier single-rail helper
    # inside the same object. Inspect both headers for inlined accesses.
    owner = source.with_name('j706f-bob-owner.h')
    policy = source.with_name('j706f-bob-policy.h')
    check_mmio(owner)
    check_mmio(policy)
    body = c_source(owner)
    require(re.search(r'^#ifdef CONFIG_TB_J706F_TOUCH_BOB_RAM\s+#include "j706f-bob-owner.h"',
                      code, re.M) and '#include "j706f-bob-policy.h"' in body and
            'static int j706f_owner_capture(' in body, 'missing BOB capture implementation')
    defaults = c_source(policy)
    require(re.findall(r'\bcapture\(ctx, (RPMH_\w+), votes\[(\d)\], 2, (\w+)\)', defaults) ==
            [('RPMH_SLEEP_STATE', '1', 'false'), ('RPMH_WAKE_ONLY_STATE', '0', 'false'),
             ('RPMH_ACTIVE_ONLY_STATE', '0', 'true')] and
            '{ ROW_ACTIVE | ROW_SLEEP, 3296000, ROW_PASS }' in defaults and
            '{ ROW_ACTIVE, 3296000, ROW_AUTO }' in defaults,
            'unexpected BOB defaults or capture order')
    return body


def check_touch_owner(out, sync=False, ao=False, bob=False):
    # Each provider intercepts its normal send function, including calls
    # before acquisition and during error recovery. Check the compiled
    # providers separately from the observer, which has no hardware API.
    require(not ao or sync, 'missing synchronization for active-only ownership')
    require(not bob or ao, 'missing active-only floor for BOB')
    root = Path(__file__).resolve().parents[3]

    def references(obj):
        deps = subprocess.check_output(['llvm-nm', '-u', out/obj], text=True)
        return {line.split()[-1] for line in deps.splitlines() if ' U ' in line}

    providers = (
        ('rail', 'drivers/regulator/qcom-rpmh-regulator', 'rpmh_regulator_send_request',
         'j706f_owner_capture(vreg, cmd, wait_for_ack)'),
        ('cx', 'drivers/pmdomain/qcom/rpmhpd', 'rpmhpd_send_corner',
         'j706f_owner_capture(pd, state, &cmd, sync)'),
    )
    api = set()
    for name, path, sender, capture in providers:
        source = root/(path + '.c')
        check_mmio(source)
        code = c_source(source)
        body = re.search(r'^static int ' + sender + r'\([^;]+?\)\s*\{(.*?)^\}', code, re.M | re.S)
        require(body and re.search(r'^#ifdef CONFIG_TB_J706F_TOUCH_OWNER_RAM\s+return ' +
                                   re.escape(capture) + r';\s+#else\b', body[1], re.M),
                'missing unconditional command capture in ' + sender)
        methods = {f'j706f_owner_{name}_{step}' for step in ('open', 'get', 'put', 'close', 'status')}
        if sync:
            if name == 'rail':
                methods.update(('j706f_owner_rail_join', 'j706f_owner_rail_handoff'))
            else:
                methods.add('j706f_owner_cx_sync')
        if ao:
            if name == 'rail':
                methods.add('j706f_owner_rail_parent')
            else:
                methods.update(('j706f_owner_ao_get', 'j706f_owner_ao_safe', 'j706f_owner_ao_abort'))
        if bob and name == 'rail':
            code = check_bob_driver(source, code)
            methods = {'j706f_bob_' + op for op in ('open', 'defaults', 'enable', 'disable', 'close', 'status')}
        require(all(re.search(r'^(?:int|bool|void) ' + method + r'\(', code, re.M) for method in methods),
                'missing owner callbacks in ' + path)
        api.update(methods)
        refs = references(path + '.o')
        required = ({'regulator_get_optional', 'regulator_enable', 'regulator_disable', 'regulator_put'}
                    if name == 'rail' else
                    {'pm_genpd_add_device', 'pm_genpd_remove_device', 'dev_pm_genpd_set_performance_state',
                     '__pm_runtime_resume', '__pm_runtime_suspend'})
        if bob and name == 'rail':
            required.update(('regulator_register', 'regulator_unregister', 'regulator_get_voltage',
                             'dummy_regulator_rdev'))
        require(required <= refs, 'missing ' + name + ' operations ' + repr(required - refs))
        forbidden = {fn for fn in refs if re.search(
            r'rpmh|mbox_|mailbox|tcs_|rsc_send|submit|write|ioremap|iomap|memremap|regmap_|'
            r'memcpy_toio|memset_io|gpio|pinctrl|i2c_|geni_|spmi_|icc_|clk_|scm_|dma_|request_irq', fn)}
        require(not forbidden, 'unexpected ' + name + ' transport dependency ' + repr(forbidden))

    profile = 'bob' if bob else 'ao' if ao else 'sync' if sync else 'owner'
    unit = 'arch/arm64/kernel/j706f-touch-' + profile
    check_mmio(root/(unit + '.c'))
    code = c_source(root/(unit + '.c'))
    steps = ['rail_open', 'cx_open', 'rail_get', 'cx_get']
    if ao:
        api.update(('j706f_ao_clock', 'msleep'))
        check_ao_clock(root, references('drivers/clk/qcom/gcc-sm7150.o'), bob)
        check_retained_floor(code)
        if bob:
            check_bob_cycle(code)
        else:
            check_ao_cycle(code)
    elif sync:
        code = check_sync_cycle(code)
        steps.extend(('cx_sync', 'rail_join', 'rail_handoff'))
    steps.extend(('cx_put', 'rail_put', 'cx_close', 'rail_close'))
    if not ao:
        require(re.findall(r'\bj706f_owner_((?:rail|cx)_(?:open|get|put|close|sync|join|handoff))\(', code) == steps,
                'unexpected power ownership sequence')
    if not sync:
        require(re.search(r'if \(providers_ok && \(fixture \? of_machine_is_compatible\("linux,dummy-virt"\) :'
                          r'\s*of_machine_is_compatible\("lenovo,tb-j706f-touch-owner"\)\)\)'
                          r'\s*ret = owner_cycle\(fixture, &mx_max, &stage\);', code),
                'missing owner machine check')
        require(code.count('c.cx_max != 6') == 3 and '(fixture && c.mx_max != 6)' in code and
                '*mx_max = c.mx_max;' in code and code.count('c.mx_max != mx_max') == 2 and
                'owner_check(true, *mx_max)' in code and 'owner_check(false, *mx_max)' in code and
                'r.exact != 1 || c.exact != 1 || r.users' in code,
                'missing owner snapshots or exact restoration')
    refs = references(unit + '.o')
    support = {'_printk', 'of_machine_compatible_match', '__stack_chk_fail', '__stack_chk_guard',
               'memset', 'memcpy', 'memcmp', 'bcmp'}
    require(api <= refs <= api | support, 'unexpected owner dependencies ' +
            repr((api - refs) | (refs - api - support)))
    print('PASS L7C and CX ownership, command capture in both providers, no RPMh submission')


def check_vote_sources(root):
    arch = root/'arch/arm64/kernel'
    soc = root/'drivers/soc/qcom'
    source = arch/'j706f-votes.c'
    policy = arch/'j706f-vote-policy.h'
    check_mmio(source)
    check_mmio(policy, offsets={'VOTE_FIELDS': '0x1ffU', 'VOTE_RAILS': '7U'})
    code = c_source(source)
    # There is no evidence for a voltage vote in the diagnostic. Only
    # the count of captured commands may change during the BOB cycle.
    require(re.findall(r'\b(?:vote_sample|j706f_rpmh_test|vote_report)\(([^()]+)\);', code) ==
            ['&before, 0', 'fixture, providers_ok', '&after, 23', '&after'] and
            re.search(r'if \(providers_ok && !fixture &&\s*'
                      r'of_machine_is_compatible\("lenovo,tb-j706f-touch-votes"\) &&\s*'
                      r'of_machine_is_compatible\("lenovo,tb-j706f-touch-rpmh"\) &&\s*'
                      r'of_machine_is_compatible\("lenovo,tb-j706f-touch-bob"\)\)\s*\{\s*'
                      r'ret = vote_sample\(&before, 0\);', code) and
            'before.rails.captured = after.rails.captured;' in code and
            'memcmp(&before, &after, sizeof(before))' in code,
            'missing physical vote observation guard or comparison')
    require(code.count('vote_sample(') == 3 and
            re.search(r'if \(fixture\)\s*\{\s*if \(providers_ok && '
                      r'of_machine_is_compatible\("linux,dummy-virt"\)\)\s*\{[^{}]*\}'
                      r'\s*goto out;\s*\}\s*if \(ret\)\s*goto out;\s*ret = vote_sample\(&after, 23\);',
                      code), 'virtual fixture must skip both hardware samples')
    require('c->resources != VOTE_RAILS || c->sleep || c->wake || c->active || c->readback' in code and
            'r->topology != VOTE_RAILS || r->defaults != VOTE_RAILS || r->enabled_known' in code and
            'r->mode_known || r->users || r->parent_unknown != 1 || r->captured != captured' in code and
            't->before != (t->after | t->overwritten) || t->stable != 1 || t->submitted' in code and
            'denied == (NO_READBACK | NO_BASELINE | NO_SUPPLY | NO_OWNERSHIP | NO_RECOVERY)' in code,
            'missing vote evidence or denial check')

    # Restrict the new provider sections independently from their existing
    # v27 operations. Disabled ACTIVE slots contribute addresses only.
    client = touch_blocks(soc/'rpmh.c', 'VOTES')
    rsc = touch_blocks(soc/'j706f-rsc.h', 'VOTES')
    rail = touch_blocks(root/'drivers/regulator/j706f-bob-owner.h', 'VOTES')
    fields = re.findall(r'\bread_tcs_cmd\(drv, drv->regs\[(\w+)\]', rsc)
    require('drv->ver.major != 1 || drv->ver.minor != 1' in rsc and 'ncpt != 16' in rsc and
            'DRV_NUM_TCS_MASK) != 8' in rsc and fields == ['RSC_DRV_CMD_ADDR'] and
            rsc.count('read_tcs_cmd(') == 1 and
            'row_rsc.rails.submitted |= j706f_rail_mask(row_rsc.pending->cmds[0].addr)' in rsc and
            'drv->ver.major != 1 || drv->ver.minor != 1' in client and
            'vote_capture_count(&before)' in rail, 'unexpected rail observation scope')
    for fn in re.findall(r'\b(\w+)\s*\(', '\n'.join((client, rsc, rail))):
        if fn == 'regulator_desc_list_voltage_linear_range':
            continue
        require(not MMIO_WRITE.search(fn) and not re.search(
            r'ioremap|memremap|write_tcs|rpmh_|rsc_send|set_trigger|mbox_|regulator_|regmap_|'
            r'i2c_|geni_|gpio|spmi_|clk_|request_irq|pm_runtime|pm_genpd_|dma_', fn),
            'unexpected vote observer operation ' + fn)


def check_inherit_sources(root):
    arch = root/'arch/arm64/kernel'
    reg = root/'drivers/regulator'
    source = arch/'j706f-inherit.c'
    policy = arch/'j706f-inherit-policy.h'
    probe = reg/'j706f-inherit-probe.h'
    for path in (source, policy, probe):
        check_mmio(path)
    code = c_source(source)
    plan = c_source(policy)
    require(re.search(r'ret = j706f_votes_test\(fixture, providers_ok\);\s*pr_info\([^;]+;\s*'
                      r'if \(ret\)\s*goto out;\s*ret = -ENODEV;\s*if \(!providers_ok\)\s*goto out;\s*'
                      r'if \(fixture\) \{\s*if \(of_machine_is_compatible\("linux,dummy-virt"\)\) '
                      r'\{[^{}]*\}\s*goto out;\s*\}', code) and
            re.findall(r'!of_machine_is_compatible\("lenovo,tb-j706f-touch-(\w+)"\)', code) ==
            ['inherit', 'votes', 'rpmh', 'bob'] and
            re.findall(r'\b(?:inherit_sample|inherit_evidence|j706f_inherit_\w+)\(&[^()]+\);', code) ==
            ['j706f_inherit_probe(&s->probe);', 'inherit_sample(&before);', 'inherit_evidence(&before);',
             'j706f_inherit_plan(&evidence);', 'j706f_inherit_refs(&refs);', 'inherit_sample(&after);',
             'inherit_evidence(&after);', 'j706f_inherit_finish(&state, &evidence);'],
            'unexpected inheritance dispatch or sample order')
    require('p->registered != VOTE_RAILS || p->cached != VOTE_RAILS || p->early' in code and
            'c->resources != VOTE_RAILS || c->sleep || c->wake || c->active || c->readback' in code and
            'r->topology != VOTE_RAILS || r->defaults != VOTE_RAILS || r->enabled_known' in code and
            'r->mode_known || r->users || r->parent_unknown != 1 || r->captured != 23' in code and
            't->before || t->after || t->overwritten || t->sleep || t->wake' in code and
            't->stable != 1 || t->submitted' in code and
            re.search(r'return \(struct vote_evidence\)\{\s*\.readable = s->cache.readback,\s*'
                      r'\.parent_known = !s->rails.parent_unknown,\s*\};', code) and
            'refs.held != VOTE_RAILS || refs.released != refs.held' in code and
            'refs.unchanged != refs.held || refs.users || refs.submitted' in code and
            'memcmp(&before, &after, sizeof(before))' in code and
            'state.known || state.adopted || state.deferred != VOTE_RAILS || state.changed' in code and
            'if (j706f_vote_denials(v))' in plan and 'memcmp(s, &next, sizeof(next))' in plan,
            'incomplete inheritance evidence or deferral')
    # Preserve the original driver registration evidence. The selector
    # alone cannot establish that the firmware supplied any ACTIVE vote.
    driver = touch_blocks(reg/'qcom-rpmh-regulator.c', 'INHERIT')
    log = c_source(probe)
    require('j706f_early_request();' in driver and 'j706f_registered(vreg, rpmh_resource_name);' in driver and
            'pmic_rpmh_data == pm6150l_vreg_data && !strcmp(pmic_id, "c")' in driver and
            'of_machine_is_compatible("lenovo,tb-j706f-touch-inherit")' in driver and
            'READ_ONCE(boot_rails.registered) != 7' in log and 'WRITE_ONCE(boot_rails.early, 1)' in log and
            '{ "bobc1", 0 }, { "ldoc7", 187 }, { "ldoc11", 0 }' in log and
            'boot_rails.registered != BIT(i) - 1' in log and 'v->enabled != -EINVAL' in log and
            'v->voltage_selector == expected[i].selector' in log and
            'boot_conflict || s->early || s->registered != 7 || s->cached != 7' in log,
            'missing regulator registration checks')
    owner = reg/'j706f-bob-owner.h'
    rail = touch_blocks(owner, 'INHERIT')
    require('ret = inherit_hold(&pdev->dev, rails, status);' in c_source(owner) and
            re.findall(r'\b(?:get_device|put_device|inherit_idle)\(([^()]+)\);', rail) ==
            ['dev, rails, status', 'rails[i].child', 'dev, rails, status', 'pins[i]', 'dev, rails, status'] and
            'for (i = BOB_COUNT - 1; i >= 0; i--)' in rail and
            'status->held |= BIT(i);' in rail and 'status->released |= BIT(i);' in rail and
            'status->held != 7 || status->released != status->held' in rail and
            'status->unchanged = status->released;' in rail and
            rail.count('ret = inherit_cache();') == 2 and rail.count('captured != 23') == 3 and
            'ret = vote_rails_visit(&sample, &status);' in rail and
            'of_property_match_string(of_root, "compatible", roots[i]) != i' in rail,
            'unbalanced or unverified regulator device references')
    for fn in re.findall(r'\b(\w+)\s*\(', '\n'.join((driver, log, rail, code, plan))):
        require(not MMIO_WRITE.search(fn) and not re.search(
            r'ioread|reads?[bwlq]|memcpy_fromio|ioremap|memremap|write_tcs|rpmh_|rsc_send|'
            r'set_trigger|mbox_|regulator_|regmap_|'
            r'i2c_|geni_|gpio|spmi_|clk_|request_irq|pm_runtime|pm_genpd_|dma_', fn),
            'unexpected inheritance operation ' + fn)


def check_rpmh_observer(out, votes=False, inherit=False):
    # The clock's original XO request runs before this test. Only the
    # provider observation functions can inspect the client and controller.
    root = Path(__file__).resolve().parents[3]
    arch = root/'arch/arm64/kernel'
    soc = root/'drivers/soc/qcom'

    def refs(source):
        obj = out/source.relative_to(root).with_suffix('.o')
        deps = subprocess.check_output(['llvm-nm', '-u', obj], text=True)
        return {line.split()[-1] for line in deps.splitlines() if ' U ' in line}

    source = arch/'j706f-rpmh.c'
    check_mmio(source)
    code = c_source(source)
    reads = {'j706f_touch_bob_observe', 'j706f_rpmh_observe', 'j706f_rsc_observe'}
    support = {'_printk', 'of_machine_compatible_match', '__stack_chk_fail', '__stack_chk_guard',
               'bcmp', 'memcmp', 'memcpy', 'memset'}
    calls = refs(source)
    require(reads <= calls <= reads | support,
            'unexpected RPMh observer references ' + repr((reads - calls) | (calls - reads - support)))
    dispatch = refs(arch/'j706f-power-trace.c')
    require(not inherit or votes, 'missing vote observer')
    entry = 'j706f_inherit_test' if inherit else 'j706f_votes_test' if votes else 'j706f_rpmh_test'
    require({fn for fn in dispatch if fn.startswith('j706f_')} == {entry},
            'wrong RPMh dispatch')
    if votes:
        check_vote_sources(root)
        providers = {'j706f_rpmh_test', 'j706f_vote_cache_observe', 'j706f_vote_rails_observe',
                     'j706f_rsc_rails_observe'}
        calls = refs(arch/'j706f-votes.c')
        require(providers <= calls <= providers | support, 'unexpected vote observer references ' +
                repr((providers - calls) | (calls - providers - support)))
    if inherit:
        check_inherit_sources(root)
        providers = {'j706f_votes_test', 'j706f_inherit_probe', 'j706f_inherit_refs',
                     'j706f_vote_cache_observe', 'j706f_vote_rails_observe', 'j706f_rsc_rails_observe'}
        calls = refs(arch/'j706f-inherit.c')
        require(providers <= calls <= providers | support, 'unexpected inheritance references ' +
                repr((providers - calls) | (calls - providers - support)))
        require({'get_device', 'put_device', 'j706f_vote_cache_observe'} <=
                refs(root/'drivers/regulator/qcom-rpmh-regulator.c'), 'missing device or cache references')
    require(re.findall(r'\b(?:j706f_touch_bob_observe|observe)\((true, true|false, true|&before|&after)\)',
                       code) == ['true, true', '&before', 'false, true', '&after'] and
            re.search(r'if \(fixture\)\s*\{\s*if \(!of_machine_is_compatible\("linux,dummy-virt"\)\)'
                      r'[^{}]*j706f_touch_bob_observe\(true, true\);\s*ret = 0;\s*goto out;\s*\}', code)
            and '!of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh")' in code
            and '!of_machine_is_compatible("lenovo,tb-j706f-touch-bob")' in code
            and 'memcmp(&before, &after, sizeof(before))' in code,
            'missing RPMh machine guard or observation pair')

    # Keep the v26 capture checks separate from the single active request
    # in the existing clock path. No batch, invalidation or control writes.
    check_mmio(soc/'rpmh.c')
    check_mmio(soc/'j706f-rsc.h')
    client = refs(soc/'rpmh.c')
    rsc = refs(soc/'rpmh-rsc.c')
    require('j706f_rsc_verified' in client and 'j706f_rpmh_expected' in rsc and
            {fn for fn in client if fn.startswith('rpmh_rsc_')} == {'rpmh_rsc_send_data'},
            'unexpected RPMh client or RSC dependency')
    client_code = c_source(soc/'rpmh.c')
    rsc_code = c_source(soc/'rpmh-rsc.c')
    guards = c_source(soc/'j706f-rsc.h')
    require('if (!xo_allow(dev, state, rpm_msg))' in client_code and
            'if (!xo_allow(dev, state, &rpm_msg))' in client_code and
            'msg == &xo.active.msg' in client_code and 'msg->num_cmds == 1' in client_code and
            'msg->cmds[0].data == 3' in client_code and 'cmd_db_read_addr("xo.lvl")' in client_code,
            'missing XO request checks')
    # Only 1.1 and major 2 use the legacy table here. Major 3 has its own
    # layout. Recheck the controller identity and command capacity.
    require('(r->major != 2 && r->major != 3 && !(r->major == 1 && r->minor == 1))' in code and
            'r->minor > 255' in code and '!drv->ver.major || drv->ver.major > 3' in guards and
            '(drv->ver.major == 1 && drv->ver.minor != 1)' in guards and
            re.search(r'drv->regs != \(drv->ver.major == 3 \? rpmh_rsc_reg_offset_ver_3_0 :'
                      r'\s*rpmh_rsc_reg_offset_ver_2_7\)', guards) and
            'drv->tcs_base != drv->base + 0xd00' in guards and
            'row_rsc.id == U32_MAX' in guards and 'row_rsc.cfg == U32_MAX' in guards and
            'readl_relaxed(drv->base + RSC_DRV_ID) != row_rsc.id' in guards and
            'readl_relaxed(drv->base + drv->regs[DRV_PRNT_CHLD_CONFIG]) != row_rsc.cfg' in guards and
            '!ncpt || ncpt > MAX_CMDS_PER_TCS' in guards,
            'missing DRV2 revision or layout guard')
    require('!j706f_rsc_allow(drv, msg)' in rsc_code and 'if (!j706f_rsc_arm(drv, tcs_id))' in rsc_code and
            'irq_status = j706f_rsc_irq(drv, irq_status, &foreign)' in rsc_code and
            'res->start == 0x18220000 && resource_size(res) == SZ_64K' in guards and
            'drv->id != 2' in guards and
            '!j706f_rpmh_expected(drv, row_rsc.pending)' in guards and
            '!s->issued || !s->complete' in guards,
            'missing APPS DRV2 slot or completion guard')
    print('PASS RPMh observer, guarded XO request and RSC completion checks')


def check_touch_observer(out, touch_power=False, touch_bias=False):
    # The observer borrows provider read methods. It owns no mappings,
    # and only its VM fixture can supply a version packet.
    root = Path(__file__).resolve().parents[3]
    arch = root/'arch/arm64/kernel'
    unit = 'j706f-touch-bias' if touch_bias else 'j706f-touch-power' if touch_power else 'j706f-touch'
    sources = {name: c_source(arch/name) for name in
               (unit + '.c', 'j706f-touch-clock.h', 'j706f-touch-pads.h', 'j706f-touch-id.h')}
    if touch_power:
        if touch_bias:
            sequence = c_source(arch/'j706f-bias-sequence.h')
            sources['j706f-bias-sequence.h'] = sequence
            require(re.findall(r'\bstep\(context, BIAS_(\w+), p\)', sequence) ==
                    ['OPEN_L7', 'OPEN_CX', 'CAPTURE', 'HOLD_L7', 'HOLD_CX', 'TRIAL',
                     'DROP_CX', 'DROP_L7', 'CLOSE_CX', 'CLOSE_L7', 'COMPARE'] and
                    re.search(r'if \(p->held_l7\) \{[^{}]*if \(p->held_cx\) \{[^{}]*'
                              r'step\(context, BIAS_TRIAL, p\)', sequence),
                    'unexpected bias ownership or cleanup sequence')
        else:
            sources['j706f-touch-transaction.h'] = c_source(arch/'j706f-touch-transaction.h')
        sources['j706f-touch-power.h'] = c_source(root/'include/soc/qcom/j706f-touch-power.h')
        # The normal provider objects include voltage and performance
        # setters. Inspect the diagnostic-only branches separately.
        for file, reader in (('regulator/qcom-rpmh-regulator.c', 'j706f_l7c_observe'),
                             ('pmdomain/qcom/rpmhpd.c', 'j706f_cx_observe')):
            sources[file] = touch_blocks(root/'drivers'/file, 'POWER')
            require('int ' + reader + '(' in sources[file], 'missing touch reader ' + reader)
    # Restrict checks in the shared drivers to the new entry points.
    pins = root/'drivers/pinctrl/qcom'
    if touch_bias:
        check_bias_providers(root)
        sources['TLMM bias'] = check_touch_bias_pins(pins/'pinctrl-msm.c')
        vm = arch/'j706f-bias-virt.c'
        check_mmio(vm)
        sim = c_source(vm)
        require(re.search(r'if \(!of_machine_is_compatible\("linux,dummy-virt"\)\)\s*'
                          r'return -ENODEV;\s*config.dev = root_device_register\("j706f-vm-provider"\)',
                          sim) and
                not re.search(r'\b(?:rpmh|i2c_|geni_|spmi_|gpiod_|of_find_|j706f_touch_)\w*\s*\(', sim),
                'unexpected physical access in touch bias fixture')
    for fn, file in (('tlmm', 'pinctrl-msm.c'), ('pmic', 'pinctrl-spmi-gpio.c')):
        body = re.findall(r'^int j706f_touch_' + fn + r'\(.*?^\}', c_source(pins/file), re.M | re.S)
        require(len(body) == 1, 'missing reserved pin reader ' + fn)
        sources[file] = body[0]
    for name, code in sources.items():
        calls = re.findall(r'\b(\w+)\s*\(', code)
        for fn in calls:
            if name == 'regulator/qcom-rpmh-regulator.c' and fn == 'regulator_desc_list_voltage_linear_range':
                continue  # Decode the cached selector from the descriptor.
            require(not MMIO_WRITE.search(fn) and
                    not re.search(r'ioremap|memremap|iomap|i2c_|geni_|clk_|regulator_|rpmh_|rpmhpd_|'
                                  r'pm_genpd_|dev_pm_opp_|icc_set_bw|icc_enable|icc_disable|'
                                  r'spmi_|gpiod_|gpio_set|gpio_request|pinctrl_|request_irq|'
                                  r'dma_|input_|drm_|reset_control|pm_runtime|^(__raw_)?read[bwlq]', fn),
                    'active touch operation in ' + name + ': ' + fn)
        require(not re.search(r'\b(__iomem|__asm__|asm)\b', code), 'direct device access in ' + name)
    code = '\n'.join(sources.values())
    observer = sources[unit + '.c']
    entry = unit.replace('-', '_') + '_observe'
    fixture, physical = observer.split('void __init ' + entry + '(', 1)
    if touch_bias:
        require(observer.count('j706f_bias_fixture()') == 1 and
                re.search(r'if \(fixture\)\s*\{\s*if \(providers_ok && '
                          r'of_machine_is_compatible\("linux,dummy-virt"\) &&\s*!j706f_bias_fixture\(\)\)'
                          r'[^{}]*return;\s*\}', physical),
                'touch bias simulation outside VM fixture')
        # This board has no independent indication of an external pull.
        # The guarded provider must never be used as a way to discover it.
        compact = re.sub(r'\s+', '', observer)
        require('structbias_sessions={};' in compact and
                not re.search(r'(?:->|\.)external\s*=', observer) and
                'caseBIAS_TRIAL:if(!s->external)return0;returnbias_provider(s,NULL);' in compact and
                'if(!j706f_rail_safe(&s->l7)||!j706f_cx_safe(s->lease)||!s->external||' in compact and
                compact.count('j706f_touch_bias(') == 1 and
                'elseif(bias_safe(s))ret=j706f_touch_bias(pdev,&s->original.pads,bias_safe,s,&s->result);'
                in compact and 'memcmp(&end,&s->original,sizeof(end))' in compact,
                'missing touch bias ownership or restoration check')
    elif touch_power:
        vm = re.search(r'\btouch_power_fixture\(void\)\s*\{.*?^\}', fixture, re.M | re.S)
        bindings = r'\.(change|read_version)\s*='
        require(vm and sorted(re.findall(bindings, vm[0])) == ['change', 'read_version'] and
                not re.search(bindings, code.replace(vm[0], '')),
                'unexpected touch transaction callbacks')
        require(physical.count('touch_power_fixture()') == 1 and
                re.search(r'if \(fixture\)\s*\{\s*if \(providers_ok && '
                          r'of_machine_is_compatible\("linux,dummy-virt"\) &&\s*touch_power_fixture\(\)\)'
                          r'[^{}]*return;\s*\}', physical),
                'touch power transaction outside VM fixture')
        # The physical path exercises the denied gate with no callbacks.
        hardware = re.sub(r'\s+', '', observer.replace(vm[0], ''))
        require(hardware.count('touch_run(') == 1 and
                'if(touch_run(&supply,NULL,NULL)!=J706F_TOUCH_UNAVAILABLE)' in hardware and
                'touch_observe_once(&a,&stage)' in hardware and
                'touch_observe_once(&b,&stage)' in hardware and 'memcmp(&a,&b,sizeof(a))' in hardware,
                'unexpected physical touch operation or missing state comparison')
    else:
        require(re.findall(r'\.read_version\s*=\s*(\w+)', code) == ['fixture_read'] and
                'j706f_touch_identify(' in fixture and physical.count('touch_fixture_check()') == 1 and
                re.search(r'if \(fixture\)\s*\{\s*if \(providers_ok && '
                          r'of_machine_is_compatible\("linux,dummy-virt"\) &&\s*touch_fixture_check\(\)\)',
                          physical), 'unexpected touch identification fixture')
    require('j706f_touch_identify(' not in physical and 'out->cx_proven = 0;' in sources['j706f-touch-clock.h'],
            'touch version reads must stay inside the virtual fixture')
    require(sorted(re.findall(r'\b(regmap_\w+)\s*\(', code)) ==
            ['regmap_get_max_register', 'regmap_read', 'regmap_read', 'regmap_read'],
            'unexpected touch register access')
    deps = subprocess.check_output(['llvm-nm', '-u', out/'arch/arm64/kernel'/(unit + '.o')], text=True)
    refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
    reads = {'dev_get_regmap', 'regmap_get_max_register', 'regmap_read',
             'j706f_touch_pmic', 'j706f_touch_tlmm'}
    if touch_power and not touch_bias:
        reads.update(('j706f_l7c_observe', 'j706f_cx_observe'))
    if touch_bias:
        reads.update(('j706f_touch_bias_probe', 'j706f_touch_bias', 'j706f_bias_fixture'))
        reads.update(f'j706f_{resource}_{step}' for resource in ('rail', 'cx')
                     for step in ('open', 'hold', 'safe', 'drop', 'close'))
        # The regulator and power-domain APIs are confined to providers
        # and virtual tests. The real observer can only call these helpers.
        support = set('''
            __of_parse_phandle_with_args __stack_chk_fail __stack_chk_guard _printk
            bcmp memcmp memchr_inv memcpy memset strcmp mutex_lock mutex_unlock
            j706f_l7c_observe j706f_cx_observe
            device_is_bound dev_driver_string of_device_is_available of_device_is_compatible
            of_find_device_by_node of_find_node_opts_by_path of_machine_compatible_match
            of_property_read_variable_u32_array platform_get_resource put_device usleep_range_state
        '''.split())
        require(refs <= reads | support, 'unexpected bias dependency ' + repr(refs - reads - support))
    require(reads <= refs, 'missing touch provider references ' + repr(reads - refs))
    require(not any(re.search(r'ioremap|iomap|memremap|regmap|write|memcpy_toio|memset_io|'
                              r'gpio|pinctrl|clk_|regulator|rpmh|spmi|dma_|request_irq|reset_control|'
                              r'pm_runtime|pm_genpd_|dev_pm_opp_|icc_|i2c_|geni_|input_|drm_', ref)
                    for ref in refs - reads),
            'unexpected touch hardware dependency')
    if touch_bias:
        print('PASS touch bias provider guards, no I2C, input or direct observer writes')
    else:
        print('PASS passive touch prerequisites, provider reads only, no I2C, input or MMIO writes')


def check_cpio(blob, init, ack=False, screen=False, kms=False):
    expected = {
        b'dev': (0o40755, 0, 0, b''),
        b'dev/console': (0o20600, 5, 1, b''),
        b'dev/kmsg': (0o20200, 1, 11, b''),
        b'init': (0o100700, 0, 0, init),
    }
    if ack:
        expected[b'binder'] = (0o40700, 0, 0, b'')
    if kms:
        expected[b'dev/dri'] = (0o40700, 0, 0, b'')
        expected[b'dev/dri/card0'] = (0o20600, 226, 0, b'')
    if screen:
        for subdir in ('dri', 'input'):
            expected[('dev/' + subdir).encode()] = (0o40700, 0, 0, b'')
        for i in range(2):
            expected[f'dev/dri/card{i}'.encode()] = (0o20600, 226, i, b'')
        for i in range(4):
            expected[f'dev/input/event{i}'.encode()] = (0o20400, 13, 64+i, b'')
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


def check_stage_tree(path, virt, mdp=False):
    def get(node, key):
        vals = subprocess.check_output(['fdtget', '-tx', path, node, key], text=True)
        return [int(v, 16) for v in vals.split()]

    def children(node):
        return set(subprocess.check_output(['fdtget', '-l', path, node], text=True).split())

    low, extra, gic, log = ((0x40000000, 0x48000000, 0x8000000, 0x46000000) if virt else
                            (0x80000000, 0xa2000000, 0x17a00000, 0xfff40000))
    root = {'cpus', 'timer', 'psci', 'chosen', 'reserved-memory',
            f'interrupt-controller@{gic:x}', f'memory@{low:x}', f'memory@{extra:x}'}
    if virt:
        root |= {'apb-pclk', 'pl011@9000000'}
    if mdp:
        from screen_check import parse
        root.update({'smmu-fixture', 'mdp-fixture'})
        dt = parse(path)
        smmu = dt['/smmu-fixture']
        display = dt['/mdp-fixture']
        require(virt and set(smmu) == {'compatible', '#iommu-cells', 'phandle'} and
                set(display) == {'compatible', 'iommus'} and
                smmu['compatible'] == '"lenovo,j706f-smmu-fixture"' and
                display['compatible'] == '"lenovo,j706f-mdp-fixture"' and
                get('/smmu-fixture', '#iommu-cells') == [2] and
                get('/mdp-fixture', 'iommus') == get('/smmu-fixture', 'phandle') + [0x800, 0x440] and
                not children('/smmu-fixture') and not children('/mdp-fixture'), 'bad mock endpoints')
    require(children('/') == root, 'unexpected test tree nodes')
    require(children('/cpus') == {f'cpu@{i if virt else i << 8:x}' for i in range(8)},
            'unexpected CPU layout')
    for start, span in [(low, 0x05000000), (extra, 0x10000000)]:
        require(get(f'/memory@{start:x}', 'reg') == [0, start, 0, span], 'RAM bank')
    require(children('/reserved-memory') == {f'ramoops@{log:x}'} and
            get(f'/reserved-memory/ramoops@{log:x}', 'reg') == [0, log, 0, 0x40000],
            'invalid persistent console range')
    tree = subprocess.check_output(['dtc', '-q', '-I', 'dtb', '-O', 'dts', path], text=True)
    allowed = {'arm,armv8', 'arm,psci-1.0', 'arm,gic-v3', 'arm,armv8-timer', 'cache', 'ramoops'}
    allowed |= {'linux,dummy-virt', 'fixed-clock', 'arm,pl011'} if virt else {'lenovo,tb-j706f-ackram'}
    if mdp:
        allowed |= {'lenovo,j706f-smmu-fixture', 'lenovo,j706f-mdp-fixture'}
    require(set(re.findall(r'compatible = "([^"]+)"', tree)) == allowed, 'unexpected devices')


def configuration(out, profile):
    smmu = profile == 'smmu'
    kms = profile == 'kms'
    splash = kms or profile == 'splash'
    mdp = splash or profile == 'mdp'
    handoff = mdp or profile == 'handoff'
    icc = handoff or smmu or profile == 'icc'
    touch_inherit = profile == 'touch-inherit'
    touch_votes = touch_inherit or profile == 'touch-votes'
    touch_rpmh = touch_votes or profile == 'touch-rpmh'
    touch_bob = touch_rpmh or profile == 'touch-bob'
    touch_ao = touch_bob or profile == 'touch-ao'
    touch_sync = touch_ao or profile == 'touch-sync'
    touch_owner = touch_sync or profile == 'touch-owner'
    touch_bias = profile == 'touch-bias'
    touch_power = touch_owner or touch_bias or profile == 'touch-power'
    touch = touch_power or profile == 'touch-id'
    pins = icc or touch or profile == 'pins'
    power = pins or profile == 'power'
    screen = profile == 'screen'
    ack = profile == 'ack'
    release = (out/'include/config/kernel.release').read_text().removesuffix('\n')
    suffix = profile if power or screen else 'ackram' if ack else 'ramdiag'
    if touch_rpmh:
        from row_image import rpmh_release
        expected = rpmh_release(profile)
    else:
        makefile = (Path(__file__).resolve().parents[3] / 'Makefile').read_text()
        sublevel = re.search(r'^SUBLEVEL = (\d+)$', makefile, re.M)
        require(sublevel, 'missing Linux sublevel')
        expected = f'6.18.{sublevel[1]}-j706f-{suffix}'
    require(release == expected, f'Diagnostic release mismatch: {release}')
    config = (out/'.config').read_bytes()
    lines = config.decode().splitlines()
    wanted = Path(__file__).resolve().parents[3]/'arch/arm64/configs/tb-j706f-diagnostic.config'
    smp = profile == 'smp'
    configs = [wanted.with_name('tb-j706f-ack-ram.fragment') if ack else wanted]
    if screen or power:
        configs = [wanted.with_name(f'tb-j706f-{profile}.config')]
    if pins:
        configs = [wanted.with_name('tb-j706f-power.config'), wanted.with_name('tb-j706f-pins.fragment')]
    if touch:
        configs.append(wanted.with_name('tb-j706f-touch-id.fragment'))
    if touch_power:
        configs.append(wanted.with_name('tb-j706f-touch-power.fragment'))
    if touch_bias:
        configs.append(wanted.with_name('tb-j706f-touch-bias.fragment'))
    if touch_owner:
        configs.append(wanted.with_name('tb-j706f-touch-owner.fragment'))
    if touch_sync:
        configs.append(wanted.with_name('tb-j706f-touch-sync.fragment'))
    if touch_ao:
        configs.append(wanted.with_name('tb-j706f-touch-ao.fragment'))
    if touch_bob:
        configs.append(wanted.with_name('tb-j706f-touch-bob.fragment'))
    if touch_rpmh:
        configs.append(wanted.with_name('tb-j706f-touch-rpmh.fragment'))
    if touch_votes:
        configs.append(wanted.with_name('tb-j706f-touch-votes.fragment'))
    if touch_inherit:
        configs.append(wanted.with_name('tb-j706f-touch-inherit.fragment'))
    if icc:
        configs.append(wanted.with_name('tb-j706f-icc.fragment'))
    if smmu:
        configs.append(wanted.with_name('tb-j706f-smmu.fragment'))
    if handoff:
        configs.append(wanted.with_name('tb-j706f-handoff.fragment'))
    if mdp:
        configs.append(wanted.with_name('tb-j706f-mdp.fragment'))
    if splash:
        configs.append(wanted.with_name('tb-j706f-splash.fragment'))
    if kms:
        configs.append(wanted.with_name('tb-j706f-kms.fragment'))
    if smp:
        configs.append(wanted.with_name('tb-j706f-diagnostic-smp.fragment'))
    requested = {line.split('=', 1)[0]: line for config_file in configs
                 for line in config_file.read_text().splitlines() if line.startswith('CONFIG_')}
    for line in requested.values():
        require(lines.count(line) == 1, 'missing configuration ' + line)
    if touch_rpmh:
        require([s for s in lines if s.startswith('CONFIG_LOCALVERSION=')] ==
                [requested['CONFIG_LOCALVERSION']], 'ambiguous RPMh local version')
    require(('CONFIG_TB_J706F_RAM_SMP=y' in lines) == smp, 'wrong CPU profile')
    require(('CONFIG_TB_J706F_ACK_RAM=y' in lines) == ack and
            ('CONFIG_TB_J706F_RAM_DIAG=y' in lines) == (not ack and not screen and not power), 'unexpected test variant')
    require(('CONFIG_TB_J706F_SCREEN_RAM=y' in lines) == screen, 'unexpected screen profile')
    require(('CONFIG_TB_J706F_POWER_RAM=y' in lines) == power, 'unexpected power profile')
    require(('CONFIG_TB_J706F_PINS_RAM=y' in lines) == pins, 'unexpected pin profile')
    require(('CONFIG_TB_J706F_TOUCH_RAM=y' in lines) == touch, 'unexpected touch profile')
    require(('CONFIG_TB_J706F_TOUCH_POWER_RAM=y' in lines) == touch_power,
            'unexpected touch power profile')
    require(('CONFIG_TB_J706F_TOUCH_BIAS_RAM=y' in lines) == touch_bias,
            'unexpected touch bias profile')
    require(('CONFIG_TB_J706F_TOUCH_OWNER_RAM=y' in lines) == touch_owner,
            'unexpected touch ownership profile')
    require(('CONFIG_TB_J706F_TOUCH_SYNC_RAM=y' in lines) == touch_sync,
            'unexpected touch sync profile')
    require(('CONFIG_TB_J706F_TOUCH_AO_RAM=y' in lines) == touch_ao,
            'unexpected active-only touch profile')
    require(('CONFIG_TB_J706F_TOUCH_BOB_RAM=y' in lines) == touch_bob,
            'unexpected shared BOB profile')
    require(('CONFIG_TB_J706F_TOUCH_RPMH_RAM=y' in lines) == touch_rpmh,
            'unexpected RPMh profile')
    require(('CONFIG_TB_J706F_TOUCH_VOTES_RAM=y' in lines) == touch_votes,
            'unexpected vote observation profile')
    require(('CONFIG_TB_J706F_TOUCH_INHERIT_RAM=y' in lines) == touch_inherit,
            'unexpected inheritance profile')
    require(('CONFIG_TB_J706F_ICC_RAM=y' in lines) == icc, 'unexpected interconnect profile')
    require(('CONFIG_TB_J706F_SMMU_RAM=y' in lines) == smmu, 'unexpected SMMU profile')
    require(('CONFIG_TB_J706F_HANDOFF_RAM=y' in lines) == handoff, 'unexpected handoff profile')
    require(('CONFIG_TB_J706F_MDP_RAM=y' in lines) == mdp, 'unexpected MDSS profile')
    require(('CONFIG_TB_J706F_SPLASH_RAM=y' in lines) == splash, 'unexpected splash profile')
    require(('CONFIG_TB_J706F_KMS_RAM=y' in lines) == kms, 'unexpected KMS profile')
    disabled = '''
        BLOCK MODULES KUNIT NET PCI HOTPLUG_CPU SCSI SCSI_UFSHCD MMC MTD USB_SUPPORT USB_GADGET
        USB_DWC3 MD BLK_DEV_DM ARCH_QCOM REGULATOR WATCHDOG CPU_FREQ CPU_IDLE
        I2C SPI DRM SOUND PWM INPUT SUSPEND HIBERNATION KEXEC
        EFI DEVTMPFS DEVMEM DEBUG_FS PROC_FS CONFIGFS_FS COREDUMP SYSVIPC
        BINFMT_SCRIPT BINFMT_MISC BOOT_CONFIG PSTORE_PMSG PSTORE_FTRACE
        PSTORE_BLK UEVENT_HELPER EXT4_FS F2FS_FS EROFS_FS SQUASHFS
    '''.split()
    if ack:
        for present in ('NET', 'ARCH_QCOM', 'PROC_FS'):
            disabled.remove(present)
        disabled += """
            NETDEVICES SPMI I3C RESET_GPIO MEDIA_SUPPORT POWER_RESET_QCOM_PON BATTERY_BQ27XXX
            RTC_CLASS QCOM_SCM QCOM_SMEM QCOM_TSENS QCOM_PM6150_USBIN CORESIGHT
            REGULATOR NVMEM KVM REMOTEPROC IIO PHY_QCOM_QMP_COMBO PWM FUSE_FS
            OVERLAY_FS NETWORK_FILESYSTEMS TYPEC QCOM_SMP2P MFD_SPMI_PMIC
            VFIO VFIO_PKVM_IOMMU PKVM_PVIOMMU UIO RFKILL NFC NET_9P SERIO
            SERIAL_8250 SERIAL_DEV_BUS SERIAL_SAMSUNG SERIAL_SPRD
            TYPEC_QCOM_PM6150_CC TYPEC_MUX_NB7VPQ904M
        """.split()
        disabled = sorted(set(disabled))
        required = """
            TB_J706F_ROW_HANDOFF ANDROID_BINDER_IPC ANDROID_BINDERFS BPF_SYSCALL
            BPF_LSM BPF_JIT_ALWAYS_ON BPF_UNPRIV_DEFAULT_OFF MEMFD_CREATE NET INET UNIX
            ARCH_QCOM PANIC_ON_OOPS STRICT_KERNEL_RWX HARDENED_USERCOPY
            SECURITY_SELINUX INIT_STACK_ALL_ZERO CFI ARM64_BTI_KERNEL RANDOMIZE_BASE
            UNMAP_KERNEL_AT_EL0 ARM64_SW_TTBR0_PAN ARM64_PAN STACKPROTECTOR_STRONG
            ARM64_PTR_AUTH_KERNEL FORTIFY_SOURCE DEBUG_LIST SLAB_FREELIST_RANDOM
            SLAB_FREELIST_HARDENED SECURITY_DMESG_RESTRICT SECCOMP_FILTER
        """.split()
        for key in required:
            require('CONFIG_' + key + '=y' in lines, 'missing ACK feature ' + key)
        for line in configs[0].read_text().splitlines():
            if line.startswith('# CONFIG_') and line.endswith(' is not set'):
                forbidden = line.split()[1] + '='
                require(not any(v.startswith(forbidden) for v in lines), line)
    if screen:
        for present in ('ARCH_QCOM', 'REGULATOR', 'I2C', 'DRM', 'INPUT', 'DEVTMPFS'):
            disabled.remove(present)
        disabled += '''
            REMOTEPROC QCOM_SMP2P QCOM_Q6V5_PAS QCOM_WDT CPUFREQ_DT
            POWER_RESET_QCOM_PON POWER_RESET_SYSCON NVMEM_QCOM_QFPROM
            BATTERY_BQ27XXX QCOM_PM6150_USBIN TYPEC USB_DWC3 USB_STORAGE
            ARM_QCOM_CPUFREQ_HW QCOM_INLINE_CRYPTO_ENGINE QCOM_SPM
            PHY_QCOM_QMP_UFS PHY_QCOM_QMP_COMBO PHY_QCOM_QUSB2
            DEVTMPFS_MOUNT GPIO_CDEV I2C_CHARDEV HID RTC_CLASS IIO MFD_ACT8945A
            NETDEVICES BT WLAN MEDIA_SUPPORT VIDEO_DEV KVM SCSI_UFS_QCOM
            DRM_FBDEV_EMULATION DRM_MSM_DP DRM_MSM_HDMI DRM_MSM_GPU_SUDO
            FW_LOADER_USER_HELPER DAX SYSFB_SIMPLEFB
        '''.split()
        for key in ('IOMMU_DEFAULT_DMA_STRICT', 'ARM_SMMU_QCOM', 'DRM_MSM_MDSS',
                    'DRM_MSM_DSI_10NM_PHY', 'DRM_SIMPLEDRM', 'TOUCHSCREEN_GOODIX_GT7386',
                    'CFI', 'FORTIFY_SOURCE', 'ARM64_PAN', 'INIT_STACK_ALL_ZERO'):
            require('CONFIG_' + key + '=y' in lines, 'missing screen feature ' + key)
    if power:
        disabled.remove('ARCH_QCOM')
        disabled.remove('REGULATOR')
        disabled += '''FB BACKLIGHT_CLASS_DEVICE INPUT_TOUCHSCREEN INPUT_EVDEV DRM_MSM
            SM_DISPCC_7150 SM_CAMCC_7150 SM_VIDEOCC_7150 QCOM_AOSS_QMP INPUT_KEYBOARD
            QCOM_GPI_DMA I2C_QCOM_GENI QCOM_GENI_SE PINCTRL_QCOM_SPMI_PMIC
            PINCTRL_SM7150 QCOM_SMP2P QCOM_SMEM QCOM_SCM QCOM_SYSMON INTERCONNECT_QCOM
            POWER_RESET_QCOM_PON POWER_RESET_SYSCON SCSI_UFS_QCOM PHY_QCOM_QMP_UFS
            SPMI_HISI3670 QCOM_PM6150_USBIN TYPEC USB_STORAGE ARM_SMMU NETDEVICES
            ARM_QCOM_CPUFREQ_HW HID RTC_CLASS MEDIA_SUPPORT IIO KVM GPIO_CDEV'''.split()
        if pins:
            # PINCTRL_MSM selects SCM. No SCM device is in the restricted tree.
            for option in ('PINCTRL_SM7150', 'PINCTRL_QCOM_SPMI_PMIC', 'QCOM_SCM'):
                disabled.remove(option)
            disabled += ['GPIO_SYSFS', 'GPIO_SIM', 'GPIO_MOCKUP', 'GPIO_AGGREGATOR']
        if touch:
            disabled += ['I2C_CHARDEV', 'TOUCHSCREEN_GOODIX_GT7386', 'IOMMU_SUPPORT',
                         'IOMMU_API', 'IOMMU_DMA', 'OF_IOMMU']
        if icc:
            disabled.remove('INTERCONNECT_QCOM')
            drivers = {line.split('=')[0] for line in lines if line.startswith('CONFIG_INTERCONNECT_QCOM')
                       and line.endswith('=y')}
            require(drivers == {'CONFIG_INTERCONNECT_QCOM' + k for k in
                                ('', '_BCM_VOTER', '_RPMH_POSSIBLE', '_RPMH', '_SM7150')},
                    'unexpected interconnect drivers')
        if smmu:
            disabled += ['IOMMU_SUPPORT', 'IOMMU_API', 'IOMMU_DMA', 'OF_IOMMU', 'ARM_SMMU_QCOM',
                         'QCOM_IOMMU', 'ARM_SMMU_V3', 'IOMMU_IO_PGTABLE']
        if handoff:
            disabled.remove('ARM_SMMU')
            disabled += ['ARM_SMMU_V3', 'ARM_SMMU_LEGACY_DT_BINDINGS', 'QCOM_IOMMU',
                         'IOMMU_DEFAULT_DMA_LAZY', 'IOMMU_DEFAULT_PASSTHROUGH', 'VFIO', 'IOMMUFD']
        if kms:
            disabled.remove('DRM')
            disabled.remove('I2C')
            disabled += ['DRM_SIMPLEDRM', 'DRM_MIPI_DSI', 'I2C_CHARDEV', 'DRM_FBDEV_EMULATION']
            require({l.split('=')[0] for l in lines if l.startswith('CONFIG_I2C') and l.endswith('=y')}
                    == {'CONFIG_I2C', 'CONFIG_I2C_BOARDINFO'}, 'unexpected I2C hardware')
        for fragment in configs:
            for line in fragment.read_text().splitlines():
                if line.startswith('# CONFIG_') and line.endswith(' is not set'):
                    key = line.split()[1]
                    if key not in requested:
                        require(key + '=y' not in lines, 'unexpected setting '+line)
    for key in disabled:
        require(not any(line.startswith('CONFIG_' + key + '=') for line in lines),
                'unexpected setting ' + key)
    # ARM64 selects the power supply and reset classes even on allnoconfig.
    # They have no charger or platform reset driver in this build.
    for line in lines:
        if power and line == 'CONFIG_REGULATOR_QCOM_RPMH=y':
            continue
        if screen and line in ('CONFIG_REGULATOR_FIXED_VOLTAGE=y', 'CONFIG_REGULATOR_QCOM_REFGEN=y',
                               'CONFIG_REGULATOR_QCOM_RPMH=y', 'CONFIG_REGULATOR_QCOM_SPMI=y'):
            continue
        if line.startswith(('CONFIG_BATTERY_', 'CONFIG_CHARGER_', 'CONFIG_POWER_RESET_',
                            'CONFIG_REGULATOR_', 'CONFIG_WATCHDOG_')):
            require(not line.endswith(('=y', '=m')), 'unexpected power driver ' + line)
    return config, release, disabled


def check(out, profile):
    from row_image import TAGS, validate_kernel

    config, release, disabled = configuration(out, profile)
    smmu = profile == 'smmu'
    kms = profile == 'kms'
    splash = kms or profile == 'splash'
    mdp = splash or profile == 'mdp'
    handoff = mdp or profile == 'handoff'
    icc = handoff or smmu or profile == 'icc'
    touch_inherit = profile == 'touch-inherit'
    touch_votes = touch_inherit or profile == 'touch-votes'
    touch_rpmh = touch_votes or profile == 'touch-rpmh'
    touch_bob = touch_rpmh or profile == 'touch-bob'
    touch_ao = touch_bob or profile == 'touch-ao'
    touch_sync = touch_ao or profile == 'touch-sync'
    touch_owner = touch_sync or profile == 'touch-owner'
    touch_bias = profile == 'touch-bias'
    touch_power = touch_owner or touch_bias or profile == 'touch-power'
    touch = touch_power or profile == 'touch-id'
    pins = icc or touch or profile == 'pins'
    power = pins or profile == 'power'
    screen = profile == 'screen'
    ack = profile == 'ack'
    smp = profile == 'smp'
    raw = (out/'arch/arm64/boot/Image').read_bytes()
    compressed = (out/'arch/arm64/boot/Image.gz').read_bytes()
    require(raw[56:60] == b'ARMd' and gzip.decompress(compressed) == raw, 'arm64 image mismatch')
    offset, span, flags = struct.unpack_from('<QQQ', raw, 8)
    require(offset == 0 and len(raw) <= span <= (78 << 20 if ack or screen or power else 16 << 20) and flags == 10,
            'unexpected kernel placement requirements')
    at = raw.index(b'IKCFG_ST' + bytes.fromhex('1f8b'))
    decoder = zlib.decompressobj(31)
    require(decoder.decompress(raw[at+8:]) == config and decoder.eof and
            decoder.unused_data.startswith(b'IKCFG_ED'), 'embedded config')
    require(b'Linux version ' + release.encode() + b' ' in raw, 'image version')
    cpio = (out/(profile+'.cpio' if screen or power else 'stage.cpio' if ack else 'diag.cpio')).read_bytes()
    require(raw.count(cpio) == 1 and cpio == (out/'usr/initramfs_inc_data').read_bytes(),
            'built-in initramfs mismatch')
    init = (out/'diag/init').read_bytes()
    require(init[:6] == bytes.fromhex('7f454c460201') and
            struct.unpack_from('<HH', init, 16) == (2, 183), 'init ELF')
    require('INTERP' not in subprocess.check_output(['readelf', '-l', out/'diag/init'], text=True),
            'unexpected interpreter')
    check_cpio(cpio, init, ack, screen, kms)
    validate_kernel(raw, profile)
    tag = TAGS[profile]
    require(tag + b'START' in init and tag + b'PASS-RESTART' in init, 'PID 1 profile')
    if touch_rpmh:
        require((out/'include/generated/utsrelease.h').read_text().splitlines() ==
                [f'#define UTS_RELEASE "{release}"'] and release.encode() + b'\0' in init,
                'inconsistent RPMh UTS or PID 1 release')
    require((tag + b'CPU-TIMERS-8-PASS' in init) == (smp or ack or screen or power), 'CPU check mismatch')
    suffix = '-smp' if smp else ''
    names = ['stage', 'stage-virt', 'native'] if ack else ['diag' + suffix, 'virt' + suffix]
    if screen:
        from screen_check import check_screen_tree
        names = ['screen', 'screen-virt', 'native']
        for key in (b'DSI-READY', b'GOODIX-READY', b'PAGE-FLIP-PASS', b'TARGETS-5-PASS',
                    b'MULTI-PASS', b'BLANK-PASS'):
            require(tag + key in init, 'missing screen test')
        require(b'isolated screen test tree selected' in raw and
                b'accepted ROW handoff into the native board tree' not in raw,
                'screen tree not isolated')
    if power:
        from power_check import check_power_tree
        names = [profile, 'mdp-virt' if mdp else 'power-virt', 'native']
        require(b'isolated ' + profile.encode() + b' test tree selected' in raw and
                b'accepted ROW handoff into the native board tree' not in raw and
                b'isolated screen test tree selected' not in raw, 'power tree not isolated')
        for item in (b'WATCH-BEGIN', b'PROBE ', b'PROVIDERS bound=', b'SPMI APID-BEGIN',
                     b'SPMI MAP-DONE', b'PMIC REV-BEGIN', b'PMIC READY'):
            require(tag + item in raw, 'missing diagnostic step ' + repr(item))
    for name in names:
        path = out/f'arch/arm64/kernel/j706f-{name}.dtb'
        dtb = path.read_bytes()
        require(raw.count(dtb) == 1, 'embedded tree ' + name)
        if power and name == profile:
            check_power_tree(path, path.with_name('j706f-native.dtb'), pins, icc, smmu,
                             handoff, mdp, splash, kms, touch, touch_power, touch_bias,
                             touch_owner, touch_sync, touch_ao, touch_bob, touch_rpmh, touch_votes,
                             touch_inherit)
        if name in ('power-virt', 'mdp-virt'):
            check_stage_tree(path, True, mdp)
        if name.startswith('screen'):
            check_screen_tree(path, name == 'screen-virt')
        if name.startswith('stage'):
            check_stage_tree(path, name == 'stage-virt')
        if name == 'native':
            external = out/'arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb'
            require(dtb == external.read_bytes(), 'native template mismatch')
    if ack:
        for key in (b'BINDER8-PASS', b'BPF-MAP-PASS', b'MEMFD-PASS'):
            require(tag + key in init, 'missing ACK selftest')
        require(b'isolated ACK test tree selected' in raw and
                b'accepted ROW handoff into the native board tree' not in raw,
                'unrestricted native path available')
    symbols = {line.split()[-1] for line in (out/'System.map').read_text().splitlines() if line}
    hook = 'j706f_row_handoff' if ack or screen or power else 'j706f_diag_handoff'
    require({hook, 'ramoops_probe', 'psci_sys_reset', 'diag_reset'} <= symbols,
            'missing diagnostic hooks')
    require(not symbols.intersection({'ufshcd_init', 'mmc_add_host', 'submit_bio',
                                      'blk_mq_alloc_disk', 'mount_bdev', 'mount_block_root', 'usb_add_gadget_udc'}),
            'storage or USB symbols present')
    if power:
        for helper in ('j706f_rpmh_test', 'j706f_rsc_verified', 'j706f_rpmh_expected',
                       'j706f_rpmh_observe', 'j706f_rsc_observe'):
            require((helper in symbols) == touch_rpmh, 'unexpected RPMh helper ' + helper)
        for helper in ('j706f_votes_test', 'j706f_vote_rails_observe', 'j706f_vote_cache_observe',
                       'j706f_rsc_rails_observe'):
            require((helper in symbols) == touch_votes, 'unexpected vote observer ' + helper)
        for helper in ('j706f_inherit_test', 'j706f_inherit_refs', 'j706f_inherit_probe'):
            require((helper in symbols) == touch_inherit, 'unexpected inheritance observer ' + helper)
        if touch_rpmh:
            require(('__dtb_j706f_touch_rpmh_begin' in symbols) == (not touch_votes) and
                    ('__dtb_j706f_touch_votes_begin' in symbols) == (profile == 'touch-votes') and
                    ('__dtb_j706f_touch_inherit_begin' in symbols) == touch_inherit and
                    '__dtb_j706f_touch_bob_begin' not in symbols and
                    tag + b'RSC DENIED stage=%u\n' in raw,
                    'incorrect RPMh tree or missing RSC denial marker')
            check_rpmh_observer(out, votes=touch_votes, inherit=touch_inherit)
        require(('j706f_touch_observe' in symbols) == (touch and not touch_power) and
                ('j706f_touch_power_observe' in symbols) == (profile == 'touch-power') and
                ('j706f_touch_bias_observe' in symbols) == touch_bias and
                ('j706f_touch_owner_observe' in symbols) == (profile == 'touch-owner') and
                ('j706f_touch_sync_observe' in symbols) == (profile == 'touch-sync') and
                ('j706f_touch_ao_observe' in symbols) == (profile == 'touch-ao') and
                ('j706f_touch_bob_observe' in symbols) == touch_bob,
                'unexpected touch observer')
        for step in ('open', 'defaults', 'enable', 'disable', 'close', 'status'):
            require(('j706f_bob_' + step in symbols) == touch_bob, 'unexpected BOB operation ' + step)
        for helper in ('j706f_owner_ao_get', 'j706f_owner_ao_safe', 'j706f_owner_ao_abort',
                       'j706f_ao_clock'):
            require((helper in symbols) == touch_ao, 'unexpected active-only helper ' + helper)
        require(('j706f_owner_rail_parent' in symbols) == (profile == 'touch-ao'),
                'unexpected L7C parent check')
        require(('j706f_owner_cx_sync' in symbols) == touch_sync, 'unexpected CX sync helper')
        for helper in ('j706f_owner_rail_join', 'j706f_owner_rail_handoff'):
            require((helper in symbols) == (touch_sync and not touch_bob),
                    'unexpected touch sync helper ' + helper)
        for provider in ('j706f_l7c_observe', 'j706f_cx_observe'):
            require((provider in symbols) == touch_power, 'unexpected provider ' + provider)
        for helper in ('j706f_bias_fixture', 'j706f_touch_bias_probe', 'j706f_touch_bias'):
            require((helper in symbols) == touch_bias, 'unexpected touch bias helper ' + helper)
        if touch:
            require(not symbols.intersection({'i2c_transfer', 'i2c_register_driver',
                                              'input_register_device', 'geni_se_init'}),
                    'unexpected touch client or bus')
            require(set(re.findall(rb'/dev/[^\0]+', init)) == {b'/dev/kmsg'} and
                    tag + b'TOUCH ' not in init, 'unexpected touch userspace')
            if touch_owner:
                check_touch_owner(out, sync=touch_sync, ao=touch_ao, bob=touch_bob)
            else:
                check_touch_observer(out, touch_power, touch_bias)
        if pins:
            require({'pmic_gpio_probe', 'sm7150_tlmm_probe', 'msm_pinctrl_probe',
                     'j706f_check_reserved'} <= symbols, 'pin controller or line check missing')
            require(not symbols.intersection({'msm_ps_hold_restart', 'msm_ps_hold_poweroff'}),
                    'unexpected pin controller reset handler')
            for marker in (b'TLMM MAPPED', b'PMIC-GPIO READ', b'%s RESERVED lines='):
                require(tag + marker in raw, 'missing pin trace')
        if icc:
            require({'qcom_icc_bcm_voter_probe', 'qcom_icc_rpmh_probe', 'icc_sync_state',
                     'j706f_icc_report', 'qcom_icc_bcm_init'} <= symbols, 'missing ICC paths')
            for marker in (b'ICC BCM ', b'ICC VOTES-OFF', b'ICC GRAPH added='):
                require(tag + marker in raw, 'missing interconnect trace')
            iccdir = out/'drivers/interconnect/qcom'
            deps = subprocess.check_output(['llvm-nm', '-u', iccdir/'bcm-voter.o',
                                            iccdir/'icc-rpmh.o', iccdir/'sm7150.o'], text=True)
            refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
            require({'cmd_db_read_addr', 'cmd_db_read_aux_data', 'icc_link_create',
                     'icc_provider_register', 'icc_sync_state'} <= refs, 'missing ICC dependencies')
            require(not any(re.search(r'rpmh_(write|invalidate)|regmap|ioremap|clk_bulk', s)
                            for s in refs), 'ICC hardware write path present')
            print('PASS ICC command DB and graph, no RPMh transfer or QoS register access')
        if smmu or handoff:
            required = {'j706f_smmu_recheck', 'j706f_snapshot_gr0'}
            forbidden = {'arm_smmu_device_reset', 'arm_smmu_device_shutdown', 'qcom_smmu_cfg_probe',
                         'arm_smmu_runtime_resume', 'arm_smmu_master_alloc_smes',
                         'arm_smmu_impl_init', 'arm_smmu_device_remove'}
            if handoff:
                required.update({'arm_smmu_device_probe', 'j706f_handoff_probe', 'j706f_import',
                                 'j706f_configure', 'j706f_lookup', 'j706f_verify', 'j706f_mock_handoff'})
                forbidden.add('j706f_smmu_probe')
            else:
                required.add('j706f_smmu_probe')
                forbidden.update({'arm_smmu_device_probe', 'iommu_device_register', 'iommu_attach_device'})
            require(required <= symbols, 'missing SMMU paths '+repr(required - symbols))
            require(not symbols.intersection(forbidden), 'unexpected IOMMU ownership path')
            for marker in (b'SMMU GR0-RO', b'SMMU ID ', b'SMMU STREAMS ', b'SMMU RECHECK',
                           b'SMMU UNCHANGED', b'SMMU CHANGED', b'SMMU REJECT '):
                require(tag + marker in raw, 'missing SMMU trace')
            monitor = out/'drivers/iommu/arm/arm-smmu/j706f-smmu.o'
            deps = subprocess.check_output(['llvm-nm', '-u', monitor], text=True)
            refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
            require({'__ioremap_prot', 'devm_register_reboot_notifier', 'iounmap'} <= refs,
                    'missing protected mapping or restart comparison')
            require(not any(re.search(r'iommu|write|regmap|scm_|clk_|rpmh_|dma_|request_irq', s)
                            for s in refs), 'SMMU monitor has unexpected hardware dependencies')
            if handoff:
                for item in (b'HANDOFF READY', b'HANDOFF routes=', b'HANDOFF VM-PASS'):
                    require(tag + item in raw, 'missing handoff checkpoint')
                base = monitor.parent
                deps = subprocess.check_output(['llvm-nm', '-u', base/'arm-smmu.o',
                                                base/'j706f-import.o'], text=True)
                refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
                require({'j706f_handoff_probe', 'j706f_configure', 'j706f_lookup'} <= refs,
                        'missing driver integration')
                require(not any(re.search(r'iommu_device_|iommu_attach|ioremap|request_irq|'
                                          r'arm_smmu_impl|clk_bulk|scm_|regmap|writel', s)
                                for s in refs), 'unexpected SMMU hardware operation')
                if mdp:
                    require({'mdp_probe_device', 'mdp_attach', 'mdp_release', 'mdp_restart',
                             'mdss_probe', 'j706f_mdp_xlate', 'j706f_mdp_register'} <= symbols,
                            'missing MDP client lifecycle')
                    deps = subprocess.check_output(['llvm-nm', '-u', base/'j706f-mdp.o'], text=True)
                    refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
                    require({'iommu_device_register', 'iommu_device_unregister',
                             'iommu_get_domain_for_dev', 'generic_device_group'} <= refs,
                            'missing IOMMU core linkage')
                    maps = {'__ioremap_prot', 'iounmap'} if kms else set()
                    require(maps <= refs and ('j706f_mdp_identity' in symbols) == kms,
                            'unexpected MDSS identity check')
                    require(not any(re.search(r'ioremap|iounmap|iommu_map|iommu_unmap|dma_|request_irq|'
                                              r'clk_|regmap|write|scm_|rpmh_|drm_|memcpy_toio|memset_io', s)
                                    for s in refs - maps), 'unexpected MDSS transfer path')
                    print('PASS 6.18 ARM SMMU handoff, one firmware-backed MDSS client, no remapping')
                else:
                    print('PASS 6.18 ARM SMMU handoff, protected GR0, no reset, registration or DMA clients')
            else:
                print('PASS SMMU monitor and restart check, no full IOMMU driver or DMA attachment')
        if splash:
            require({'j706f_splash_acquire', 'row_capture', 'row_release', 'row_prepare'} <= symbols,
                    'missing splash lifecycle')
            require(not symbols.intersection({'dispcc_sm7150_probe', 'dsi_host_transfer',
                                             'fb_register_client'}),
                    'unexpected panel, clock or scanout path')
            fixture = out/'drivers/clk/qcom/j706f-splash.o'
            deps = subprocess.check_output(['llvm-nm', '-u', fixture], text=True)
            refs = {line.split()[-1] for line in deps.splitlines() if ' U ' in line}
            require({'__ioremap_prot', 'iounmap', 'devm_clk_hw_register', 'regmap_read',
                     'clk_bulk_enable', 'clk_bulk_disable', 'clk_bulk_prepare', 'clk_bulk_unprepare'}
                    <= refs, 'missing protected MMIO or inherited clock references')
            require(not any(re.search(r'write|regmap_update|clk_set|reset_control|regulator_|'
                                      r'(^|_)i2c_|dma_|drm_|request_irq|dsi_|memremap|'
                                      r'^ioremap$|devm_ioremap', s) for s in refs),
                    'unexpected display reconfiguration')
            for marker in (b'READONLY', b'ADOPTED', b'SKIPPED', b'VM-GUARDS', b'RECHECK',
                           b'UNCHANGED', b'CHANGED', b'RELEASED'):
                require(tag + b'SPLASH '+marker in raw, 'missing splash marker')
            print('PASS retained display clocks and protected status pages, no DSI register writes')
        clocks = out/'drivers/clk/qcom/gcc-sm7150.o'
        nm = subprocess.check_output(['llvm-nm', clocks], text=True)
        registered = {line.split()[-1] for line in nm.splitlines()
                      if re.search(r' [dD] (gcc_|gpll)', line)}
        require(registered == {'gcc_power_test_clocks', 'gcc_sm7150_driver', 'gpll0',
                               'gpll0_out_even', 'gcc_cpuss_ahb_clk_src', 'gcc_cpuss_ahb_clk',
                               'gcc_sys_noc_cpuss_ahb_clk'}, 'unexpected GCC registration data')
        require(' U qcom_cc_probe' in nm and ' U regmap_update_bits' not in nm,
                'unexpected GCC setup path')
        print('PASS five core GCC clocks, no peripheral clock or reset table')
        require({'power_watch_begin', 'power_watch_report', 'gcc_sm7150_probe',
                 'spmi_pmic_arb_probe', 'pmic_spmi_probe', 'rpmh_regulator_probe',
                 'clk_rpmh_probe', 'rpmh_rsc_probe', 'rpmhpd_probe'} <= symbols,
                'missing power probe or notifier')
        if kms:
            drivers = Path(__file__).resolve().parents[3]/'drivers'
            tiny = drivers/'gpu/drm/tiny'
            smmu_dir = drivers/'iommu/arm/arm-smmu'
            check_kms_mmio(tiny/'j706f-kms.c')
            check_mmio(tiny/'j706f-dpu.h')
            check_mmio(tiny/'j706f-source.h',
                       offsets={'ROW_SPLASH_BASE': '0x9c000000U', 'ROW_SPLASH_SIZE': '0x01700000U',
                                'ROW_PITCH': '(2560U * 4)', 'ROW_FRAME_BYTES': '(ROW_PITCH * ROW_HEIGHT)'})
            check_pixel_mmio(tiny/'j706f-pixels.h')
            check_frame_mmio(tiny/'j706f-frame.h')
            check_refresh_mmio(tiny/'j706f-refresh.h')
            check_mmio(smmu_dir/'j706f-smmu.c', readonly_map=True)
            check_mmio(smmu_dir/'j706f-import.c')
            check_mmio(smmu_dir/'j706f-mdp.c')
            check_mmio(smmu_dir/'j706f-identity.h', readonly_map=True)
            check_mmio(drivers/'clk/qcom/j706f-splash.c', readonly_map=True)
            require({'drm_dev_register', 'drm_simple_display_pipe_init', 'j706f_kms_register',
                     'row_enable', 'row_disable', 'row_status', 'row_handover', 'j706f_kms_route',
                     'row_finish', 'row_program', 'row_advance', 'drm_atomic_helper_commit'} <= symbols,
                    'missing atomic KMS pipeline')
            require(not symbols.intersection({'row_latch', 'row_observe', 'row_wait_idle',
                                              'row_colors', 'row_plan'}),
                    'stale KMS path present')
            pid1 = c_source(Path(__file__).with_name('kms.h'))
            require(re.findall(r'\b(?:MAP_DUMB|__NR_mmap|SETCRTC|show_frames|__NR_munmap)\b', pid1) ==
                    ['__NR_mmap', 'show_frames', 'MAP_DUMB', 'SETCRTC', 'show_frames',
                     'SETCRTC', '__NR_munmap'] and
                    re.findall(r'MODE\(SETCRTC,\s*&(\w+)\)', pid1) == ['set', 'off'] and
                    'DRM_FORMAT_XRGB8888' in pid1 and 'draw_frame((__u32 *)addr, 0)' in pid1 and
                    'draw_frame(pixels, frame + 1)' in pid1 and 'frame < 32' in pid1 and
                    'ADVANCE DRM_IOW(DRM_COMMAND_BASE + 1, __u32)' in pid1 and
                    'sys(__NR_ioctl, fd, ADVANCE, PTR(&frame), 0)' in pid1 and
                    'next.tv_nsec += 250000000' in pid1 and
                    '__NR_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME' in pid1,
                    'unexpected KMS framebuffer lifecycle or timing')
            require(set(re.findall(rb'/dev/[^\0]+', init)) == {b'/dev/kmsg', b'/dev/dri/card0'} and
                    set(re.findall(tag + rb'KMS ([^\0\n]+)', init)) ==
                    {b'OPEN', b'MODE-OK', b'BUFFER-OK', b'SHOW', b'FRAMES-OK', b'RESTORE-OK',
                     b'USER-PASS', b'USER-FAIL'},
                    'unexpected KMS userspace')
            for marker in (b'DSI link=', b'MIXER index=', b'SNAPSHOT-OK', b'GUARD sample=',
                           b'INVALID sample=', b'MISMATCH sample=', b'ROUTE-FAIL sample=',
                           b'SOURCE-FAIL reason=', b'IDENTITY-FAIL code=', b'FRAME-FAIL index=',
                           b'RESTORE-FAIL code=',
                           b'REJECT code=', b'UNREGISTERED'):
                require(tag + b'KMS ' + marker in raw, 'missing KMS trace ' + repr(marker))
            obj = out/'drivers/gpu/drm/tiny/j706f-kms.o'
            calls = subprocess.check_output(['llvm-nm', '-u', obj], text=True)
            refs = {line.split()[-1] for line in calls.splitlines() if ' U ' in line}
            maps = {'__ioremap_prot', 'devm_ioremap', 'devm_ioremap_wc', 'memcpy_toio', 'memcpy_fromio'}
            require(maps | {'iounmap', 'drm_gem_fb_vmap', 'drm_gem_fb_vunmap',
                            'j706f_mdp_identity', 'j706f_kms_route', 'j706f_kms_streams',
                            'j706f_kms_streams_valid', 'j706f_kms_tx', 'j706f_kms_mdp_ready'} <= refs,
                    'missing KMS MMIO or link checks')
            require(not any(re.search(r'ioremap|iommu_|dma_|i2c_|clk_|regulator_|mipi_dsi|'
                                      r'memremap|request_irq|reset_control|regmap|write|'
                                      r'memcpy_toio|memset_io', ref)
                            for ref in refs - maps),
                    'unexpected KMS mapping, write or power operation')
            print('PASS fixed-mode KMS, protected source, mixer and SMMU checks, '
                  'writes limited to INTF1 TE/autorefresh, CTL0 and reserved scanout pixels')
        else:
            require(not symbols.intersection({'drm_dev_register', 'drm_atomic_commit'}),
                    'DRM driver in non-KMS power profile')
        require(not symbols.intersection({'gt7386_probe', 'geni_i2c_probe', 'rm69380_probe',
                                         'msm_drm_init', 'evdev_init',
                                         'dsi_host_attach', 'disp_cc_sm7150_probe'}),
                'display or input driver present')
    require({'ttynull_open', 'diag_report'} <= symbols, 'console or diagnosis missing')
    print(f'PASS {release} {profile}, {len(disabled)} excluded features, {12 if screen else 5 if ack else 6 if kms else 4} initramfs entries')
    print(f'Image.gz {len(compressed)} bytes, sha256 {hashlib.sha256(compressed).hexdigest()}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('out', type=Path)
    parser.add_argument('--profile', choices=('single', 'smp', 'ack', 'screen', 'power', 'pins',
                                            'icc', 'smmu', 'handoff', 'mdp', 'splash', 'kms',
                                            'touch-id', 'touch-power', 'touch-bias', 'touch-owner',
                                            'touch-sync', 'touch-ao', 'touch-bob', 'touch-rpmh',
                                            'touch-votes', 'touch-inherit'),
                        default='single')
    args = parser.parse_args()
    check(args.out, args.profile)
