#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare actual BPF object metadata against the J706F loader's compiled contract."""
import argparse
import importlib.util
import re
from pathlib import Path

# Upstream Linux command IDs shared by Android userspace and this backport.
MAP_TYPES = {'HASH': 1, 'ARRAY': 2, 'LRU_HASH': 9, 'LPM_TRIE': 11, 'SK_STORAGE': 24,
             'DEVMAP_HASH': 25, 'RINGBUF': 27}
MAP_FLAGS = {'0': 0, 'BPF_F_NO_PREALLOC': 1, 'BPF_F_MMAPABLE': 1 << 10}
PROG_TYPES = {'SOCKET_FILTER': 1, 'SCHED_CLS': 3, 'SCHED_ACT': 4, 'CGROUP_SKB': 8,
              'CGROUP_SOCK': 9, 'CGROUP_SOCK_ADDR': 18, 'CGROUP_SOCKOPT': 25}
ATTACH = {'INET_INGRESS': 0, 'INET_EGRESS': 1, 'INET4_BIND': 8, 'INET6_BIND': 9,
          'INET4_CONNECT': 10, 'INET6_CONNECT': 11, 'UDP4_SENDMSG': 14, 'UDP6_SENDMSG': 15,
          'UDP4_RECVMSG': 19, 'UDP6_RECVMSG': 20, 'GETSOCKOPT': 21, 'SETSOCKOPT': 22,
          'INET_SOCK_RELEASE': 34}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def contract(header, family):
    def table(suffix, pattern):
        data = header.split(f' k{family.capitalize()}{suffix}[] = {{\n', 1)[1].split('};', 1)[0]
        rows = re.findall(pattern, data)
        require(len(rows) == data.count('{'), f'{family} {suffix} manifest record mismatch')
        require(len({row[0] for row in rows}) == len(rows), f'{family} {suffix} duplicate paths')
        return rows

    maps = table('Maps', r'\{"([^"]+)", BPF_MAP_TYPE_(\w+), (\w+)\},')
    progs = table('Programs', r'\{"([^"]+)",\s*BPF_PROG_TYPE_(\w+), BPF_CGROUP_(\w+)\},')
    return ({pin: (MAP_TYPES[t], MAP_FLAGS[f]) for pin, t, f in maps},
            {pin: (PROG_TYPES[t], ATTACH[a]) for pin, t, a in progs})


def validate(source, checker, objects=None):
    spec = importlib.util.spec_from_file_location('j706f_elf', checker)
    audit = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(audit)
    header = (source / 'bpf/headers/include/bpf/J706fContract.h').read_text()
    loader = (source / 'bpf/loader/NetBpfLoad.cpp').read_text()
    handler = (source / 'bpf/netd/BpfHandler.cpp').read_text()
    require('bpf_object__btf_fd(obj) < 0' in loader and 'j706f::complete(' in loader, 'BTF gate')
    require('if (isJ706FBackport() || errno != EINVAL)' in loader, 'raw BTF fallback')
    require(loader.count('bpf(BPF_OBJ_GET_INFO_BY_FD, &') >= 2 and
            'objectAttr.info.info_len' in loader and 'mapAttr.info.info_len' in loader and
            'object.id && keyType && valueType && map.btf_id == object.id' in header and
            'map.btf_key_type_id == keyType && map.btf_value_type_id == valueType' in header,
            'missing kernel key/value BTF readback')
    raw = loader.split('static int createMaps(', 1)[1].split('static void applyRelo(', 1)[0]
    lib = loader.split('static int pinMaps(', 1)[1].split('static int pinProgs(', 1)[0]
    for name, block, key, value in [('offload', raw, 'req.btf_key_type_id', 'req.btf_value_type_id'),
                                    ('netd', lib, 'bpf_map__btf_key_type_id(m)', 'bpf_map__btf_value_type_id(m)')]:
        proof = block.split('!verifyJ706FMapBtf(', 1)
        require(len(proof) == 2 and 'j706f::requiresMapBtf(' in proof[0] and
                key in proof[1].split('pinMap(', 1)[0] and value in proof[1].split('pinMap(', 1)[0]
                and 'return -EINVAL;' in proof[1].split('pinMap(', 1)[0],
                f'{name} pinning requires BTF validation')
    require(loader.index('if (!runningAsRoot || !has_platform_netbpfload_rc)') <
            loader.index('if (!loadAllObjects())') <
            loader.rindex('createDir("/sys/fs/bpf/netd_shared/mainline_done")'),
            'completion marker before proof')
    require(handler.index('access("/sys/fs/bpf/netd_shared/mainline_done", F_OK)') <
            handler.index('RETURN_IF_NOT_OK(attachProgramToCgroup('), 'handler marker absent')
    require(handler.index('if (bpf::attachProgram(') <
            handler.index('bpf::j706f::sameProgram('), 'must query after attachment')
    require('bpf::j706f::sameProgram(expected, queryProgram(cgroupFd, type))' in handler,
            'missing program identity proof')
    require(handler.count('RETURN_IF_NOT_OK(attachProgramToCgroup(') == 15,
            'expected 14 required cgroup attachments plus later L4S')
    for family, prefix, count, expected in [
            ('netd', '/sys/fs/bpf/netd_shared/', 35, audit.NETD),
            ('offload', '/sys/fs/bpf/tethering/', 9, audit.OFFLOAD)]:
        metadata, hooks = contract(header, family)
        require(len(metadata) == count, f'{family} map inventory')
        require(hooks == {f'{prefix}prog_{family}_{k}': v for k, v in expected.items()},
                f'{family} program ABI')
        require(f'BPFROOT "{family}@j706f.o"' in loader, f'{family} variant path')
        if objects is not None:
            elf = audit.Elf(objects / f'{family}@j706f.o')
            maps = elf.records('map', family, True)
            programs = elf.records('prog', family, True)
            require(metadata == {v.pin: (v.fields[0], v.fields[4]) for v in maps.values()},
                    f'{family} object map ABI')
            require(hooks == {v.pin: v.fields[:2] for v in programs.values()},
                    f'{family} object program ABI')
        print(f'{family} {len(metadata)} maps {len(hooks)} programs, '
              + ('ELF metadata matches' if objects else 'static checks only'))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('source', type=Path, help='Patched packages/modules/Connectivity')
    ap.add_argument('checker', type=Path, help='Path to the matching check_elf.py')
    ap.add_argument('--objects', type=Path, help='Directory containing netd@j706f.o and offload@j706f.o')
    args = ap.parse_args()
    validate(args.source, args.checker, args.objects)
