#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read ARM64 ELF metadata and count emitted SCS instrumentation on the build VM."""
from pathlib import Path
import mmap
import re
import struct
import sys

SHDR = struct.Struct('<IIQQQQIIQQ')
SYMBOL = struct.Struct('<IBBHQQ')
# STR X30,[X18],#8 and LDR X30,[X18,#-8]!
PUSH = bytes.fromhex('5e8600f8')
POP = bytes.fromhex('5e8e5ff8')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def inspect(path, module):
    with path.open('rb') as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as elf:
        require(elf[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<H', elf, 18)[0] == 183,
                f'{path.name} ARM64 ELF')
        shoff = struct.unpack_from('<Q', elf, 40)[0]
        width, count, name_table = struct.unpack_from('<3H', elf, 58)
        require(width == SHDR.size and count > name_table, 'section table')
        sections = [SHDR.unpack_from(elf, shoff + i*width) for i in range(count)]
        def name(table, offset):
            start = sections[table][4] + offset
            end = elf.find(b'\x00', start, sections[table][4] + sections[table][5])
            require(end >= start, 'ELF string table')
            return elf[start:end]
        syms = {}
        stores = loads = 0
        for sec in sections:
            if sec[1] == 2:
                require(sec[9] == SYMBOL.size, 'symbol table')
                for offset in range(sec[4], sec[4] + sec[5], sec[9]):
                    label, info, other, index, addr, size = SYMBOL.unpack_from(elf, offset)
                    if not label or not index or index >= len(sections):
                        continue
                    key = name(sec[6], label)
                    if key in (b'__cfi_check', b'__cfi_slowpath', b'init_shadow_call_stack',
                               b'init_thread_union', b'__start_init_task', b'__end_init_task',
                               b'arch_bpf_jit_check_func'):
                        syms[key] = (addr, size, index, info)
            if sec[1] == 1 and (sec[2] & 6) == 6:
                code = elf[sec[4]:sec[4] + sec[5]]
                stores += code.count(PUSH)
                loads += code.count(POP)
        require(b'__cfi_check' in syms, f'{path.name} missing cross-DSO CFI entry')
        addr, size, index, info = syms[b'__cfi_check']
        require(info & 15 == 2 and sections[index][2] & 4 and not addr % 4096,
                f'{path.name} CFI entry alignment or type')
        if module:
            require(name(name_table, sections[index][0]) == b'.text' and sections[index][8] >= 4096,
                    f'{path.name} module CFI section layout')
        else:
            require(b'__cfi_slowpath' in syms, 'kernel cross-DSO CFI path')
            require(b'arch_bpf_jit_check_func' in syms and syms[b'arch_bpf_jit_check_func'][3] >> 4 != 2,
                    'architecture JIT validation missing')
            boot = syms[b'init_thread_union']
            scs = syms[b'init_shadow_call_stack']
            require(boot[0] % 32768 == 0 and boot[1] == 16384, 'boot stack alignment')
            require(boot[0] == syms[b'__start_init_task'][0] and
                    boot[0] + boot[1] == syms[b'__end_init_task'][0], 'initial task bounds')
            require(scs[0] % 1024 == 0 and scs[1] == 1024, 'initial SCS alignment')
            require(scs[0]+scs[1] <= boot[0] or boot[0]+boot[1] <= scs[0], 'overlapping stacks')
            require(stores > 100 and loads > 100, 'ARM64 SCS pair count')
        return stores, loads


def check_versions(out, modules):
    """Compare the per-module genksyms output to the modpost results."""
    expected = {}
    for item in modules:
        owner = item.removeprefix('kernel/').removesuffix('.ko')
        versions = out / (owner + '.o.symversions')
        if not versions.exists():
            continue
        for line in versions.read_text().splitlines():
            entry = re.fullmatch(r'__crc_(\w+) = (0x[0-9a-fA-F]+);', line)
            require(entry is not None, f'invalid genksyms record for {owner}')
            expected[owner, entry[1]] = int(entry[2], 16)
    actual = {}
    rows = (out/'Module.symvers').read_text().splitlines()
    for row in rows:
        crc, name, owner, *_ = row.split()
        require(int(crc, 16) != 0, f'missing version for {name}')
        if owner != 'vmlinux':
            actual[owner.removesuffix('.lto'), name] = int(crc, 16)
    require(expected and actual == expected, 'module export versions differ from genksyms')
    print('PASS', len(rows), 'versioned exports including', len(actual), 'module symbols')


def main(out):
    config = set((out/'.config').read_text().splitlines())
    for key in ('ARM64', 'ARM64_4K_PAGES', 'VMAP_STACK', 'MODVERSIONS', 'CC_STACKPROTECTOR_STRONG',
                'SHADOW_CALL_STACK', 'CFI', 'CFI_CLANG',
                'CFI_CLANG_SHADOW', 'LTO', 'LTO_CLANG', 'CC_IS_CLANG', 'LD_IS_LLD', 'AS_IS_LLVM'):
        require('CONFIG_' + key + '=y' in config, 'requires ' + key)
    require('CONFIG_CFI_PERMISSIVE=y' not in config, 'CFI must be enforced')
    optimization = '-O2' if 'CONFIG_QCA_CLD_WLAN=m' in config else '-Os'
    verify_flags = ('-fintegrated-as', optimization, '-flto=thin', '-ffixed-x18',
                    '-fsanitize=shadow-call-stack', '-fsanitize=cfi',
                    '-fsanitize-cfi-cross-dso', '-fno-sanitize-cfi-canonical-jump-tables')
    for unit in ('kernel/.fork.o.cmd', 'kernel/.kheaders.o.cmd', 'security/selinux/.hooks.o.cmd'):
        line = (out/unit).read_text().splitlines()[0].split()
        require(all(f in line for f in verify_flags), f'{unit} instrumentation flags')
        require('-fno-sanitize=cfi' not in line, f'{unit} CFI disabled')
        stack_flags = [f for f in line if f.startswith(('-fstack-protector', '-fno-stack-protector'))]
        require(stack_flags and stack_flags[-1] == '-fstack-protector-strong',
                f'{unit} requires strong stack protection')
    for unit in ('arch/arm64/kernel/.head.o.cmd', 'arch/arm64/kernel/.entry.o.cmd'):
        line = (out/unit).read_text().splitlines()[0].split()
        require('-fintegrated-as' in line and '-no-integrated-as' not in line,
                f'{unit} integrated assembler')
    stores, loads = inspect(out/'vmlinux', False)
    print('PASS vmlinux CFI entries and boot stack layout, SCS stores', stores, 'loads', loads)
    modules = (out/'modules.order').read_text().splitlines()
    check_versions(out, modules)
    total_stores = total_loads = 0
    for mod in modules:
        path = out / mod.removeprefix('kernel/')
        stores, loads = inspect(path, True)
        total_stores += stores
        total_loads += loads
        print(path.name, 'SCS stores', stores, 'loads', loads)
    require(total_stores and total_loads, 'no module SCS instrumentation')
    print('PASS CFI entries and SCS code in', len(modules), 'modules')


if __name__ == '__main__':
    main(Path(sys.argv[1]))
