#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the pinned Connectivity object patch without compiling or loading any code."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile
from check_elf import NETD, OFFLOAD, check

HERE = Path(__file__).resolve().parents[1]


def profile(source, selected):
    """Evaluate just the single independent product guard, preserving other directives."""
    active = True
    guarded = False
    out = []
    for line in source.splitlines():
        if line in ("#ifdef J706F_BPF_BACKPORT", "#ifndef J706F_BPF_BACKPORT"):
            check(not guarded, "nested profile guard")
            guarded = True
            active = selected if line.startswith("#ifdef") else not selected
        elif guarded and line == "#else":
            active = not active
        elif guarded and line == "#endif":
            guarded = False
            active = True
        elif active:
            out.append(line)
    check(not guarded, "unclosed product guard")
    return "\n".join(out)


def compact(source):
    source = re.sub(r'//[^\n]*|/\*.*?\*/', '', source, flags=re.S)
    return re.sub(r'\s+', '', source)


def normal(source):
    for feature, part in (("GSO", "5, 4"), ("RELATIVE_LOAD", "4, 19"),
                          ("SK_STORAGE", "5, 10"), ("RINGBUF", "5, 10")):
        name = "SKB_GSO" if feature == "GSO" else feature
        source = source.replace(f'HAS_{name}(kver)', f'KVER_IS_AT_LEAST(kver, {part})')
    return compact(source)


def compare(original, target):
    progs = target / 'bpf/progs'
    for f in ['netd.c', 'tcpAccECN.h', 'offload.c']:
        before = (original / 'bpf/progs' / f).read_text()
        after = profile((progs / f).read_text(), False)
        check(normal(after) == compact(before), f'default implementation changed in {f}')
    netd = profile((progs / 'netd.c').read_text(), True)
    offload = profile((progs / 'offload.c').read_text(), True)
    helper = (progs / 'include/bpf_helpers.h').read_text()
    original_helper = (original / 'bpf/progs/include/bpf_helpers.h').read_text()
    check(compact(helper[helper.index('#define DEFINE_BPF_MAP_RECORD('):].replace(
        '#define DEFINE_BPF_MAP_RECORD(', '#define DEFINE_BPF_MAP_BASE(', 1)) ==
          compact(original_helper[original_helper.index('#define DEFINE_BPF_MAP_BASE('):]),
          "upstream helper or pin layout changed")
    for f in ['netd', 'offload']:
        wrapper = (progs / f'{f}@j706f.c').read_text()
        check(f'#include "{f}.c"' in wrapper and '#ifndef J706F_BPF_BACKPORT' in wrapper, f)
        check(f'name: "{f}@j706f.o"' in (progs / 'Android.bp').read_text(), 'Soong module')
        check(f'"{f}@j706f.o"' in (target / 'Tethering/apex/Android.bp').read_text(), 'APEX')
    check((progs / 'Android.bp').read_text().count('"-DJ706F_BPF_BACKPORT"') == 2,
          "opt-in must be restricted to the new objects")
    check('#define KVER_4_14_357 KVER(4, 14, 357)' in helper and
          '#define KVER_4_15 KVER(4, 15, 0)' in helper and
          '#define NETBPFLOAD_J706F_END_VER (NETBPFLOAD_26Q2_VER + 1)' in helper,
          'unsupported profile range')
    checks = re.findall(r'^DEFINE_(?:PEARL_NETD|XTBPF_PROG|SYS_BPF_PROG)\((\w+), (\w+)\)', netd, re.M)
    netd_keys = [kind + '_' + name for kind, name in checks]
    check(len(netd_keys) == len(NETD) == 19 and set(netd_keys) == set(NETD), 'netd pin inventory')
    off_keys = ['schedcls_' + name for name in re.findall(
        r'^DEFINE_PEARL_OFFLOAD\((\w+)\)', offload, re.M)]
    check(len(off_keys) == len(OFFLOAD) == 8 and set(off_keys) == set(OFFLOAD), 'offload inventory')
    check('DEFINE_BPF_PROG' not in profile((progs / 'tcpAccECN.h').read_text(), True),
          'unsupported L4S program')
    for f in (netd, offload):
        check(not re.search(r'KVER_[56]_\d+', f), "foreign minimum passed into program")
        check('DEFINE_OPTIONAL_BPF_PROG' not in f, "unexpected optional fallback")
    print("Original branches unchanged, product selectors match 19 netd and 8 offload sections")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('checkout', type=Path, help='unmodified pinned Connectivity source')
    args = parser.parse_args()
    files = (HERE / 'inputs.sha256').read_text().splitlines()
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)
        for line in files:
            digest, name = line.split('  ')
            data = (args.checkout / name).read_bytes()
            check(hashlib.sha256(data).hexdigest() == digest, f'base mismatch in {name}')
            p = temp / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        subprocess.run(['git', 'apply', '--whitespace=error-all', str(HERE / 'j706f-objects.patch')],
                       cwd=temp, check=True)
        compare(args.checkout, temp)


if __name__ == '__main__':
    main()
