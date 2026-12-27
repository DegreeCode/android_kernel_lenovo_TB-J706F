#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Turn the two validated API 37 ELFs into private virt test inputs."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "qa"))

from check_elf import Elf, check, compare, region, string
from btf_fixups import prepare


def debug_info(elf, btf):
    """Read function and line info for each inlined netd program."""
    strings_off, strings_size = struct.unpack_from("<II", btf, 16)
    strings = region(btf, struct.unpack_from("<I", btf, 4)[0] + strings_off, strings_size)
    ext = elf.get(elf.byname[".BTF.ext"])
    magic, version, flags, hdr_len, off, size, loff, lsize = struct.unpack_from("<HBB5I", ext)
    check((magic, version, flags) == (0xeb9f, 1, 0) and hdr_len >= 24, "BTF.ext")
    data = region(ext, hdr_len + off, size)
    rec_size = struct.unpack_from("<I", data)[0]
    check(rec_size == 8, "function record size")
    result = {}
    cursor = 4
    while cursor < size:
        key, count = struct.unpack_from("<II", data, cursor)
        name = string(strings, key)
        check(count == 1 and name not in result, f"unexpected subprogram in {name}")
        insn_off, type_id = struct.unpack_from("<II", data, cursor + 8)
        check(insn_off == 0 and type_id != 0, "expected inline object function")
        result[name] = type_id
        cursor += 8 + count * rec_size
    check(cursor == size, "function metadata truncated")
    source = region(ext, hdr_len + loff, lsize)
    check(struct.unpack_from("<I", source)[0] == 16, "line record size")
    lines = {}
    cursor = 4
    while cursor < lsize:
        key, count = struct.unpack_from("<II", source, cursor)
        name = string(strings, key)
        check(count and name in result and name not in lines, "unexpected line section")
        records = region(source, cursor + 8, count * 16)
        cursor += 8 + count * 16
        code = elf.get(elf.byname[name])
        lines[name] = []
        previous = -1
        for pos, filename, text, line_col in struct.iter_unpack("<IIII", records):
            # These ELFs contain one function per section. libbpf changes
            # byte offsets to instruction offsets, with no subprogram delta.
            check(previous < pos < len(code) and pos % 8 == 0 and code[pos] != 0 and
                  (previous >= 0 or pos == 0) and max(filename, text) < len(strings),
                  f"invalid BTF line record in {name}")
            lines[name].append((pos // 8, filename, text, line_col))
            previous = pos
    check(cursor == lsize and lines.keys() == result.keys(), "line metadata truncated")
    return result, lines


def record_data(lines, label, data):
    check(len(data) > 0, "empty fixture")
    lines.append(f"static const unsigned char {label}[] = {{")
    for pos in range(0, len(data), 24):
        lines.append("  " + ",".join(str(b) for b in data[pos:pos+24]) + ",")
    lines.append("};")


def relocations(elf, sec, short, offsets):
    used = {}
    code = elf.get(sec)
    for rel in elf.sections:
        if rel.info != elf.sections.index(sec) or rel.type not in (4, 9):
            continue
        check(elf.sections[rel.link].name == ".symtab", "relocation links")
        fmt = "<QQq" if rel.type == 4 else "<QQ"
        for off, info, *addend in struct.iter_unpack(fmt, elf.get(rel)):
            idx = off // 8
            sym = elf.syms[info >> 32]
            check(info & 0xffffffff == 1 and (not addend or addend == [0]) and
                  off % 8 == 0 and off + 16 <= len(code) and idx not in used and
                  code[off] == 0x18 and code[off+1] <= 10 and
                  code[off+2:off+16] == bytes(14), f"unexpected map fixup {short}")
            check(sym.name in offsets and elf.sections[sym.shndx].name == ".maps",
                  f"unknown map dependency {sym.name}")
            used[idx] = offsets[sym.name]
    return sorted(used.items())


def generate(directory):
    data = ["/* Generated for an isolated guest from checked J706F ELF metadata. */"]
    images = []
    maps = []
    programs = []
    for ordinal, family in enumerate(["offload", "netd"]):
        report = compare(directory, family)
        path = directory / (family + "@j706f.o")
        elf = Elf(path)
        metadata = elf.records("map", family, True)
        entries = elf.records("prog", family, True)
        btf, ids = prepare(elf, manual=family == "offload")
        check(ids.keys() == metadata.keys(), "BTF map inventory")
        if family == "netd":
            funcs, lines = debug_info(elf, btf)
            check(len(funcs) == len(entries), "netd BTF entry points")
        record_data(data, f"types{ordinal}", btf)
        images.append(f'  {{"{family}", types{ordinal}, sizeof(types{ordinal})}},')
        offsets = {}
        for key, entry in metadata.items():
            check(re.fullmatch(r'[A-Za-z0-9_]+', key), "map name")
            offsets[key] = len(maps)
            k, v = ids[key]
            kind, ksize, vsize, count, flags = entry.fields[:5]
            if kind in (25, 27):
                check((k, v) == (0, 0), "unexpected devmap or ring BTF IDs")
            else:
                check(k and v, "missing BTF type IDs")
            maps.append(f'  {{"{key}", {ordinal}, {kind}, {ksize}, {vsize}, '
                        f'{count}, {flags}, {k}, {v}}},')
        for key, entry in entries.items():
            name = entry.name.removesuffix("_def")
            check(re.fullmatch(r'[A-Za-z0-9_]+', name), "program name")
            syms = [s for s in elf.syms if s.name == name and (s.info & 15) == 2]
            check(len(syms) == 1 and syms[0].value == 0, f"program symbol {key}")
            sec = elf.sections[syms[0].shndx]
            check(sec.name.partition("$")[0].replace("/", "_") == key and
                  sec.size == syms[0].size and sec.size % 8 == 0, sec.name)
            code = elf.get(sec)
            fixups = relocations(elf, sec, key, offsets)
            i = len(programs)
            record_data(data, f"code{i}", code)
            if fixups:
                data.append(f"static const struct fixup fix{i}[] = {{")
                for insn, target in fixups:
                    data.append(f"  {{{insn}, {target}}},")
                data.append("};")
            kind, attach = entry.fields[:2]
            fun = funcs[sec.name] if family == 'netd' else 0
            line_ptr, line_count = 'NULL', 0
            if fun:
                line_ptr, line_count = f'line{i}', len(lines[sec.name])
                data.append(f"static const struct bpf_line_info {line_ptr}[] = {{")
                for row in lines[sec.name]:
                    data.append("  {" + ",".join(str(n) for n in row) + "},")
                data.append("};")
            ptr = f'fix{i}' if fixups else 'NULL'
            programs.append(f'  {{"{key}", {ordinal}, {kind}, {attach}, {fun}, '
                            f'code{i}, sizeof(code{i}), {ptr}, {len(fixups)}, '
                            f'"{name}", {line_ptr}, {line_count}}},')
        print(path.name, hashlib.sha256(elf.raw).hexdigest(), report, flush=True)

    check(len(maps) == 44 and len(programs) == 27, "fixture count")
    for kind, items in (("image", images), ("mapping", maps), ("program", programs)):
        data.append(f"static const struct {kind} {kind}s[] = {{")
        data.extend(items)
        data.append("};")
    return "\n".join(data) + "\n"


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("input", type=Path)
    p.add_argument("output", type=Path)
    args = p.parse_args()
    args.output.write_text(generate(args.input))
