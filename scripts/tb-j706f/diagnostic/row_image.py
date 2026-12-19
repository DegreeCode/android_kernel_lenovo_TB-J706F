#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Wrap the isolated 4 KiB RAM diagnostic for the ROW loader's 512 KiB offset."""
import argparse
import gzip
from pathlib import Path
import re
import runpy
import struct

ALIGN = 2 * 1024 * 1024
ROW_OFFSET = 512 * 1024
PAD = ALIGN - ROW_OFFSET
MAGIC = b'ARMd'
HEADER = struct.Struct('<II6Q4sI')
NOP = 0xd503201f
BRANCH = 0x14000000
# Reject earlier KMS experiments, including the v18 mixer-only pattern.
VERSIONS = {
    'single': 2, 'smp': 3, 'ack': 4, 'screen': 5, 'power': 6, 'pins': 7,
    'icc': 8, 'smmu': 9, 'handoff': 10, 'mdp': 11, 'splash': 12, 'kms': 19,
    'touch-id': 20, 'touch-power': 21, 'touch-bias': 22, 'touch-owner': 23, 'touch-sync': 24,
    'touch-ao': 25, 'touch-bob': 26, 'touch-rpmh': 27, 'touch-votes': 28, 'touch-inherit': 29,
}
TAGS = {name: f'J706F-DIAG-v{version} '.encode() for name, version in VERSIONS.items()}
TOUCH_NAMES = {tag: name.encode() for name, tag in TAGS.items() if name.startswith('touch-')}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def image_tag(raw):
    tags = set(re.findall(rb'J706F-DIAG-v\d+ ', raw))
    require(len(tags) == 1, 'ambiguous diagnostic profile')
    tag = tags.pop()
    require(tag in TAGS.values(), 'unsupported diagnostic version')
    return tag


def rpmh_release(profile='touch-rpmh'):
    require(profile in ('touch-rpmh', 'touch-votes', 'touch-inherit'), 'unknown RPMh release profile')
    root = Path(__file__).resolve().parents[3]
    naming = runpy.run_path(str(root/'scripts/tb-j706f/revanta-version.py'))
    if profile != 'touch-inherit':
        # Each archived image retains its own revision as the board advances.
        fragment = root/f'arch/arm64/configs/tb-j706f-{profile}.fragment'
        suffix = naming['RETIRED' if profile == 'touch-rpmh' else 'VOTES']
        require(re.findall(r'^CONFIG_LOCALVERSION=(.*)$', fragment.read_text(), re.M) ==
                [f'"{suffix}"'], 'unexpected archived RPMh diagnostic release')
        return '6.18.68' + suffix
    linux, _, suffix = naming['versions']()
    return linux + suffix


def validate_kernel(raw, profile=None):
    require(len(raw) >= HEADER.size, 'truncated kernel')
    _, _, offset, span, flags, r1, r2, r3, magic, pe = HEADER.unpack_from(raw)
    require(magic == MAGIC and flags == 10 and offset == pe == r1 == r2 == r3 == 0,
            'expected a non-EFI 4 KiB little-endian arm64 kernel with zero text offset')
    tag = image_tag(raw)
    require(profile is None or tag == TAGS[profile], 'unexpected diagnostic profile')
    ack = tag == TAGS['ack']
    screen = tag == TAGS['screen']
    power = tag == TAGS['power']
    pins = tag == TAGS['pins']
    touch_bias = tag == TAGS['touch-bias']
    touch_power = touch_bias or tag == TAGS['touch-power']
    touch = tag in TOUCH_NAMES
    icc = tag == TAGS['icc']
    smmu = tag == TAGS['smmu']
    handoff = tag == TAGS['handoff']
    mdp = tag == TAGS['mdp']
    splash = tag == TAGS['splash']
    kms = tag == TAGS['kms']
    if kms:
        require(b'-j706f-kms' in raw and b'isolated kms test tree selected' in raw,
                'wrong isolated KMS kernel')
        # Kernel markers must survive the VM-only stalled PID 1 substitution.
        for op in (b'HANDOVER\n', b'SOURCE pipes=', b'IDENTITY-OK\n', b'MASTER intf=', b'TRACK phase=',
                   b'TE-OFF\n', b'AUTO-OFF\n', b'DRAIN samples=', b'TE-ON\n',
                   b'SAVED bytes=', b'FRAME index=%u samples=',
                   b'COMMIT-OK\n', b'RESTORE-BEGIN\n', b'PIXELS-RESTORED\n',
                   b'CONFIG-RESTORED\n', b'RESUMED\n', b'DISABLED\n',
                   b'ROLLBACK code=', b'HANDOVER-FAIL step='):
            require(tag + b'KMS ' + op in raw, 'missing KMS transaction marker ' + repr(op))
        for op in (b'GBR-ROWS', b'WAIT ', b'RESTORED\n', b'LINK sample=', b'OBSERVE',
                   b'READONLY', b'WINDOW ', b'FIFO link=', b'PERIOD link=', b'PATTERN-OK',
                   b'PREPARE restore=', b'TX restore=', b'READBACK restore=', b'MIXER-RESTORED'):
            require(tag + b'KMS ' + op not in raw, 'stale KMS marker ' + repr(op))
    elif splash:
        require(b'-j706f-splash' in raw and b'isolated splash test tree selected' in raw,
                'wrong continuous splash kernel')
    elif mdp:
        require(b'-j706f-mdp' in raw and b'isolated mdp test tree selected' in raw,
                'wrong MDP handoff kernel')
    elif handoff:
        require(b'-j706f-handoff' in raw and b'isolated handoff test tree selected' in raw,
                'wrong SMMU handoff kernel')
    elif smmu:
        require(b'-j706f-smmu' in raw and b'isolated smmu test tree selected' in raw,
                'wrong SMMU monitor kernel')
    elif icc:
        require(b'-j706f-icc' in raw and b'isolated icc test tree selected' in raw,
                'wrong interconnect test kernel')
    elif touch:
        name = TOUCH_NAMES[tag]
        marker = b'TB-J706F: isolated ' + name + b' test tree selected'
        require(marker in raw, 'wrong isolated touch kernel')
        if name in (b'touch-rpmh', b'touch-votes', b'touch-inherit'):
            # The short release alone cannot identify this profile. Require
            # the isolated diagnostic tree and its observation markers too.
            compatible = b'lenovo,tb-j706f-touch-rpmh\0lenovo,tb-j706f-touch-bob\0'
            if name in (b'touch-votes', b'touch-inherit'):
                compatible = b'lenovo,tb-j706f-touch-votes\0' + compatible
            if name == b'touch-inherit':
                compatible = b'lenovo,tb-j706f-touch-inherit\0' + compatible
            release = rpmh_release(name.decode()).encode()
            require(set(re.findall(rb'Linux version ([^ \0\n]+) ', raw)) == {release},
                    'wrong RPMh kernel version')
            require(set(re.findall(rb'TB-J706F: isolated [^\n\0]+ test tree selected', raw)) == {marker} and
                    compatible in raw and
                    b'accepted ROW handoff into the native board tree' not in raw,
                    'RPMh diagnostic tree not isolated')
            traces = {b'BEGIN fixture=%u', b'VIRTUAL hardware=0',
                      b'CLIENT wake=%u active=%u done=%u cached=%u clean=%u blocked=%u',
                      b'RSC major=%u minor=%u ncpt=%u idle=%u sleep=%u wake=%u',
                      b'TX attempts=%u triggered=%u irq=%u issued=%u complete=%u unchanged=%u',
                      b'END samples=%u stable=%u added=0 result=%d'}
            require(set(re.findall(tag + rb'RPMH ([^\0\n]*)\n', raw)) == traces and
                    tag + b'RSC DENIED stage=%u\n' in raw,
                    'incomplete or unexpected RPMh observation markers')
            votes = set()
            if name in (b'touch-votes', b'touch-inherit'):
                votes = {
                    b'BEGIN fixture=%u', b'VIRTUAL hardware=0',
                    b'RSC before=%u after=%u overwritten=%u sleep=%u wake=%u stable=%u',
                    b'CACHE resources=%u sleep=%u wake=%u active=%u readback=%u',
                    b'RAILS topology=%u defaults=%u enabled_known=%u mode_known=%u users=%u parent_unknown=%u captured=%u',
                    b'GATE known=%u denied=%u allowed=%u submitted=%u',
                    b'END samples=%u stable=%u result=%d',
                }
            require(set(re.findall(tag + rb'VOTES ([^\0\n]*)\n', raw)) == votes,
                    'incomplete or unexpected vote observation markers')
            inherit = set()
            if name == b'touch-inherit':
                inherit = {
                    b'BEGIN fixture=%u', b'VIRTUAL hardware=0',
                    b'PROBE registered=%u cached=%u early=%u',
                    b'REFS held=%u released=%u unchanged=%u users=%u submitted=%u',
                    b'STATE known=%u adopted=%u deferred=%u changed=%u',
                    b'END samples=%u stable=%u result=%d',
                }
            require(set(re.findall(tag + rb'INHERIT ([^\0\n]*)\n', raw)) == inherit,
                    'incomplete or unexpected inheritance markers')
        else:
            require(b'-j706f-' + name in raw, 'wrong isolated touch release')
        # Keep both VM outcomes and the complete physical trace in the
        # kernel, even in the stalled-init image. Reject cross-profile traces.
        expected = {b'BEGIN', b'PADS flags=%u', b'END', b'ERROR stage=%u code=%d',
                    b'CLOCK votes=%u running=%u hwcg=%u dfs=%u source=%u divider=%u cx=%u rate=%u',
                    b'VM-PASS', b'VM-FAIL'}
        if name in (b'touch-bob', b'touch-rpmh', b'touch-votes', b'touch-inherit'):
            expected = {b'BEGIN fixture=%u capture=1',
                        b'SOURCE hz=%u branches=%u', b'AO users=%u level=%u arc=%u',
                        b'DEFAULT mv=%u sleep=%u wake=%u active=%u words=%u',
                        b'SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u',
                        b'FIRST both=%u survivor=%u users=%u full=%u single=%u off=%u',
                        b'SECOND both=%u survivor=%u users=%u full=%u single=%u off=%u',
                        b'FLOOR users=%u cx=%u mx=%u arc=%u',
                        b'CLOSED bob=%u cx=%u mask=%u retained=%u users=%u submitted=0 transfers=0',
                        b'ERROR stage=%u code=%d', b'END result=%d'}
        elif name == b'touch-ao':
            expected = {b'BEGIN fixture=%u capture=1',
                        b'SOURCE hz=%u branches=%u shared=%u dummy=%u',
                        b'AO users=%u level=%u arc=%u',
                        b'ACQUIRE users=%u rail=%u arc=%u cx_max=%u mx_max=%u',
                        b'SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u',
                        b'JOIN users=%u rail=%u', b'HANDOFF users=%u rail=%u',
                        b'RELEASE users=%u rail=%u arc=%u',
                        b'FLOOR users=%u active_cx=%u active_mx=%u wake_cx=%u wake_mx=%u sleep=0',
                        b'CLOSED rail=%u cx=%u mask=%u retained=%u submitted=0 transfers=0',
                        b'ERROR stage=%u code=%d', b'END result=%d'}
        elif name == b'touch-sync':
            expected = {b'BEGIN fixture=%u capture=1',
                        b'ACQUIRE users=%u rail=%u arc=%u cx_max=%u mx_max=%u',
                        b'SYNC mask=%u cx=%u mx=%u mx_level=%u arc=%u',
                        b'JOIN users=%u rail=%u', b'HANDOFF users=%u rail=%u',
                        b'RELEASE users=%u rail=%u arc=%u zero=1',
                        b'CLOSED rail=%u cx=%u mask=%u submitted=0 transfers=0',
                        b'ERROR stage=%u code=%d', b'END result=%d'}
        elif name == b'touch-owner':
            expected = {b'BEGIN fixture=%u capture=1', b'ACQUIRE users=%u mv=3000 level=64 rail=%u arc=%u',
                        b'RELEASE users=%u rail=%u arc=%u cx_max=%u mx_max=%u',
                        b'CLOSED rail=%u cx=%u submitted=0 transfers=0',
                        b'ERROR stage=%u code=%d', b'END result=%d'}
        elif touch_bias:
            expected.update((b'L7C consumer=%u users=%u cache=%u selector=%u target=%u eligible=%u',
                             b'CX attached=%u clients=%u enabled=%u synced=%u level=%u peer=%u owner=%u',
                             b'BIAS p6=%u p7=%u reserved=%u free=%u quiet=%u',
                             b'LEASE l7=%u cx=%u external=%u',
                             b'RESTORE issued=%u changed=%u restored=%u exact=%u',
                             b'RELEASE rail_closed=1 cx_closed=1 users=%u clients=%u',
                             b'UNCHANGED samples=2 transfers=0'))
        elif touch_power:
            expected.update((b'L7C cache=%u selector=%u target=%u live=0',
                             b'CX levels=%u low_svs=%u enabled=%u synced=%u live=0',
                             b'BUS gpio=%u oe=%u bias=%u drive=%u',
                             b'BLOCKED rail=0 cx=0 transfers=0', b'UNCHANGED samples=2 writes=0'))
        else:
            expected.add(b'UNAVAILABLE rail=0 cx=0 transfers=0')
        actual = set(re.findall(tag + rb'TOUCH ([^\0\n]*)\n', raw))
        require(actual == expected, 'unexpected touch markers ' + repr(actual ^ expected))
        for op in (b'KMS ', b'GOODIX-READY', b'TOUCH ID-OK', b'TOUCH TRANSFER'):
            require(tag + op not in raw, 'unexpected transfer or display path in touch profile')
    elif pins:
        require(b'-j706f-pins' in raw and b'isolated pins test tree selected' in raw,
                'wrong pin test kernel')
    elif power:
        require(b'-j706f-power' in raw and b'isolated power test tree selected' in raw,
                'wrong power test kernel')
    elif screen:
        require(b'-j706f-screen' in raw and b'isolated screen test tree selected' in raw,
                'wrong screen test kernel')
    elif ack:
        require(b'-j706f-ackram' in raw and b'isolated ACK test tree selected' in raw,
                'wrong ACK test kernel')
    else:
        require(b'-j706f-ramdiag' in raw, 'wrong diagnostic build')
    limit = 80 if ack or screen or power or pins or touch or icc or smmu or handoff or mdp or splash or kms else 16
    require(len(raw) <= span and ROW_OFFSET + PAD + span <= limit * 1024 * 1024,
            'image footprint too large for this diagnostic profile')
    return span


def wrap(raw):
    return loader_envelope(raw, validate_kernel(raw))


def loader_envelope(raw, span):
    """Build only the alignment header. Callers validate the profile separately."""
    require(len(raw) <= span, 'payload larger than executable span')
    # code1 is an A64 B imm26 at byte 4, relative to the address of code1.
    # It skips zero padding without copying memory or touching x0 through x3.
    branch = BRANCH | ((PAD - 4) // 4)
    header = HEADER.pack(NOP, branch, ROW_OFFSET, PAD + span, 10, 0, 0, 0, MAGIC, 0)
    return header.ljust(PAD, bytes(1)) + raw


def unwrap(data):
    require(len(data) > PAD + HEADER.size, 'truncated ROW image')
    nop, branch, offset, span, flags, r1, r2, r3, magic, pe = HEADER.unpack_from(data)
    require(nop == NOP and branch >> 26 == BRANCH >> 26, 'invalid entry instructions')
    dest = 4 + ((branch & 0x03ffffff) << 2)
    require(dest == PAD and not any(data[HEADER.size:dest]), 'bad branch or nonzero padding')
    require(offset == ROW_OFFSET and (offset + dest) % ALIGN == 0, 'misaligned entry')
    require(magic == MAGIC and flags == 10 and pe == r1 == r2 == r3 == 0, 'bad ROW header')
    raw = data[dest:]
    require(span == dest + validate_kernel(raw), 'incorrect memory footprint')
    return raw


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    boot = parser.parse_args().out/'arch/arm64/boot'
    original = (boot/'Image').read_bytes()
    packed = gzip.compress(wrap(original), mtime=0)
    require(unwrap(gzip.decompress(packed)) == original, 'changed inner kernel')
    (boot/'Image-row.gz').write_bytes(packed)
    print(f'PASS ROW offset {ROW_OFFSET:#x} + entry padding {PAD:#x} = {ALIGN:#x}')
