#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the unmodified platform loader and device version policy, offline."""
import argparse
import hashlib
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent


def require(ok, message):
    if not ok:
        raise ValueError(message)


def source_files(root):
    require(root is not None, 'pass the pinned system/bpf checkout')
    result = {}
    for entry in (HERE / 'source.sha256').read_text().splitlines():
        digest, name = entry.split('  ')
        p = root / name
        data = p.read_bytes()
        require(hashlib.sha256(data).hexdigest() == digest, 'unexpected revision of ' + name)
        result[name] = data.decode()
    return result


def validate(src):
    loader = src['loader/bpfloader.rs']
    version = loader.split('fn kernel_version()', 1)[1].split('fn set_skip_loading(', 1)[0]
    require('uname(buf.as_mut_ptr())' in version and 'parse_release(release)' in version,
            'no direct uname release parser')
    require('let mut iter = release.splitn(3' in loader and
            loader.count('leading_number(iter.next()') == 3, 'release parser changed')
    desc = loader.split('filename: "/system/etc/bpf/bpfRingbufProg.bpf",', 1)[1].split(
        '..BPF_FILE_DESC_DEFAULT', 1)[0]
    for expected in ['critical: true,', 'skip_on_user: true,',
                     'MapDesc::new(GID_ROOT, PERM_GRW, "test_ringbuf")',
                     'ProgDesc::new(GID_ROOT, "skfilter_ringbuf_test")']:
        require(expected in desc, 'missing critical platform descriptor field')
    require('allow_missing: false,' in loader and 'allow_missing:' not in desc,
            'critical file can be absent')
    require('if file_desc.skip_on_user && is_user_build()?' in loader and
            'Ok(build_string == "user")' in loader, 'userdebug must execute the test')
    require('let mut loaded_file = open_file.load()?' in loader and
            'if file_desc.critical {\n                panic!' in loader,
            'critical program errors must stop boot')
    require('if section_name.starts_with("skfilter/")' in loader and
            'prog.set_prog_type(ProgramType::SocketFilter)' in loader,
            'ringbuf fixture is not selected as socket filter')
    required = src['loader/Android.bp'].split('debuggable: {', 1)[1].split('},', 1)[0]
    require('"bpfRingbufProg.bpf"' in required, 'missing userdebug build dependency')
    require('libbpf_prog {' in src['progs/Android.bp'] and
            'name: "bpfRingbufProg.bpf"' in src['progs/Android.bp'],
            'missing libbpf build rule')
    definitions = src['include/defs/android_bpf_defs.h'].split('#else  // LIBBPF DISABLED', 1)[0]
    macro = definitions.split('#define DEFINE_BPF_PROG_KVER(', 1)[1].split('\n\n', 1)[0]
    require(macro.count('kver') == 1 and 'DEFINE_BPF_PROG(' in macro,
            'the platform macro now interprets kver')
    ring = src['progs/bpfRingbufProg.c']
    require('DEFINE_BPF_RINGBUF(test_ringbuf, __u64, 4096,' in ring and
            'bpf_test_ringbuf_reserve()' in ring and 'bpf_test_ringbuf_submit(output)' in ring,
            'unexpected ringbuf test payload')
    legacy = src['loader/Loader.cpp']
    require('if (!android::bpf::loadAllElfObjects())' in legacy and
            'exit(121);' in legacy and '"/apex/com.android.tethering/bin/netbpfload", "done"' in legacy,
            'legacy platform handoff or critical error behavior changed')


def check_property_text(text):
    for line in text.splitlines():
        line = line.lstrip()
        if line.startswith(('#', '//')):
            continue
        require('ro.bpf.kver_override' not in line, 'unexpected BPF kernel version override')


def check_properties(root):
    require(root.is_dir(), 'missing property root')
    checked = 0
    for p in root.rglob('*'):
        if p.is_file() and not p.is_symlink() and p.suffix in ('.prop', '.mk', '.bp', '.rc'):
            check_property_text(p.read_text())
            checked += 1
    require(checked > 0, 'no property inputs found')
    return checked


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--sources', type=Path, required=True, help='pinned LineageOS system/bpf tree')
    p.add_argument('--properties', type=Path, action='append', required=True,
                   help='device or generated property tree, repeat for each partition')
    args = p.parse_args()
    validate(source_files(args.sources))
    n = sum(check_properties(path) for path in args.properties)
    print('PASS platform loader, six pinned files, userdebug critical ringbuf,',
          n, 'property inputs without a version override')


if __name__ == '__main__':
    main()
