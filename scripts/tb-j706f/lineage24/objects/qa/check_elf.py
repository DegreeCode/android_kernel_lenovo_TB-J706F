#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare offline A17 Connectivity ELF contracts. No BPF syscalls or device access."""
import argparse
import json
import struct
from collections import namedtuple
from pathlib import Path

# KVER in Connectivity uses a 16-bit patch field, unlike LINUX_VERSION_CODE.
BASE = 5 << 24 | 10 << 16
LOW, HIGH = 4 << 24 | 14 << 16 | 357, 4 << 24 | 15 << 16
API = 3700
MAP = struct.Struct("<8I2i2I70s70sI")
PROG = struct.Struct("<6IB3s2i70s70sI")
Section = namedtuple("Section", "name type flags addr offset size link info align entsize")
Symbol = namedtuple("Symbol", "name info other shndx value size")
Entry = namedtuple("Entry", "name pin fields low high minapi maxapi")
# The pinned C source uses cgroupsock (default attach type), not cgroupsockcreate.
NETD = {
    "ingress_stats": (8, 0), "egress_stats": (8, 1),
    "cgroupsock_inet_create": (9, 0), "cgroupsockrelease_inet_release": (9, 34),
    "bind4_inet4_bind": (18, 8), "bind6_inet6_bind": (18, 9),
    "connect4_inet4_connect": (18, 10), "connect6_inet6_connect": (18, 11),
    "sendmsg4_udp4_sendmsg": (18, 14), "sendmsg6_udp6_sendmsg": (18, 15),
    "recvmsg4_udp4_recvmsg": (18, 19), "recvmsg6_udp6_recvmsg": (18, 20),
    "getsockopt_prog": (25, 21), "setsockopt_prog": (25, 22),
    "schedact_ingress_account": (4, 0),
    **{f"skfilter_{n}_xtbpf": (1, 0) for n in ("ingress", "egress", "allowlist", "denylist")},
}
OFFLOAD = {f"schedcls_tether_{direction}{ip}_{fmt}": (3, 0)
           for direction in ("upstream", "downstream") for ip in (4, 6)
           for fmt in ("ether", "rawip")}


def check(ok, what):
    if not ok:
        raise ValueError(what)


def string(data, start=0):
    check(0 <= start < len(data), "string offset out of bounds")
    return data[start:data.index(b"\0", start)].decode("ascii")


def region(data, offset, length):
    check(0 <= offset <= len(data) - length, "out of bounds")
    return data[offset:offset + length]


class Elf:
    """The relevant subset of ELF64 LSB BPF relocatable objects."""
    def __init__(self, path):
        self.raw = path.read_bytes()
        ident, kind, arch, _, _, _, off, _, _, _, _, size, count, names = struct.unpack_from(
            "<16sHHIQQQIHHHHHH", self.raw)
        check(ident[:7] == b"\x7fELF\2\1\1" and (kind, arch) == (1, 247),
              f"{path.name} must be an ELF64 little-endian BPF object")
        check(size == 64 and 0 < names < count, "invalid section table")
        self.sections = [Section(*s) for s in struct.iter_unpack(
            "<IIQQQQIIQQ", region(self.raw, off, size * count))]
        shstr = self.get(self.sections[names])
        self.sections = [s._replace(name=string(shstr, s.name)) for s in self.sections]
        self.byname = {s.name: s for s in self.sections}
        check(len(self.sections) == len(self.byname), "duplicate section name")
        syms = self.byname[".symtab"]
        check(syms.entsize == 24, "invalid symbol size")
        strs = self.get(self.sections[syms.link])
        self.syms = [Symbol(string(strs, sym[0]), *sym[1:]) for sym in
                     struct.iter_unpack("<IBBHQQ", self.get(syms))]
        check(self.get(self.byname["license"]).rstrip(b"\0") == b"Apache 2.0", "license")

    def get(self, section):
        return region(self.raw, section.offset, section.size)

    def objects(self, section):
        idx = self.sections.index(self.byname[section])
        return sorted((s for s in self.syms if s.shndx == idx and s.info & 15 == 1),
                      key=lambda s: s.value)

    def records(self, kind, family, target):
        layout = PROG if kind == "prog" else MAP
        name = ".android_" + kind + "s"
        data = self.get(self.byname[name])
        syms = self.objects(name)
        check(len(syms) * layout.size == len(data), f"{name} symbol count")
        result = {}
        for i, sym in enumerate(syms):
            check((sym.value, sym.size) == (i * layout.size, layout.size), sym.name)
            rec = layout.unpack_from(data, sym.value)
            create, pin, index = string(rec[-3]), string(rec[-2]), rec[-1]
            short = pin[index:]
            folder = "netd_shared" if family == "netd" else "tethering"
            check(short and pin == f"/sys/fs/bpf/{folder}/{kind}_{family}_{short}", pin)
            if kind == "map":
                minimum, maximum, low, high = rec[8:12]
                fields = (*rec[:8], create, index)
                check(sym.name == short + "_def", f"map symbol {short}")
            else:
                low, high, optional, pad, minimum, maximum = rec[4:10]
                fields = (*rec[:4], create, index)
                check(pad == bytes(3), f"program padding {short}")
            if target:
                check((low, high, minimum, maximum) == (LOW, HIGH, API, API + 1),
                      f"{short} unexpected selection bounds {low:x}..{high:x} {minimum}..{maximum}")
            elif not (low <= BASE < high and minimum <= API < maximum):
                continue
            if kind == "prog":
                check(not optional, f"optional program {short}")
            check(short not in result, f"duplicate selected pin {pin}")
            result[short] = Entry(sym.name, pin, fields, low, high, minimum, maximum)
        return result

    def programs(self, entries, maps, target):
        result = {}
        selected = {value.name for value in entries.values()}
        for idx, sec in enumerate(self.sections):
            if sec.name.startswith(".") or "/" not in sec.name:
                continue
            funcs = [s for s in self.syms if s.shndx == idx and s.info & 15 == 2]
            check(len(funcs) == 1 and funcs[0].value == 0, f"ambiguous program {sec.name}")
            name = funcs[0].name + "_def"
            if name not in selected and not target:
                continue
            short = sec.name.partition("$")[0].replace("/", "_")
            check(short in entries and entries[short].name == name and short not in result, name)
            check(sec.flags & 4 and sec.size > 0 and sec.size % 8 == 0, sec.name)
            code = self.get(sec)
            helpers = set()
            for opcode, regs, _, imm in struct.iter_unpack("<BBhi", code):
                if opcode == 0x85:
                    check(regs >> 4 == 0, f"unexpected non-helper call {short}")
                    helpers.add(imm)
            used = set()
            for rel in self.sections:
                if rel.type not in (4, 9) or rel.info != idx:
                    continue
                if target and short.startswith("schedcls_tether_"):
                    # Android's manual offload loader inspects only the
                    # SHT_REL immediately following the program section.
                    check(rel.type == 9 and rel.entsize == 16 and
                          rel.name == ".rel" + sec.name and self.sections[idx + 1] == rel,
                          f"NetBpfLoad cannot read relocation section for {short}")
                check(self.sections[rel.link].name == ".symtab", f"relocation table {short}")
                fmt = "<QQq" if rel.type == 4 else "<QQ"
                for offset, info, *_ in struct.iter_unpack(fmt, self.get(rel)):
                    sym = self.syms[info >> 32]
                    check(info & 0xffffffff == 1 and offset % 8 == 0 and
                          offset + 16 <= sec.size and code[offset] == 0x18,
                          f"map relocation {short}")
                    check(sym.name in maps and self.sections[sym.shndx].name == ".maps",
                          f"{short} requires missing map {sym.name}")
                    used.add(sym.name)
            result[short] = (helpers, used)
        check(result.keys() == entries.keys(), "missing executable program")
        return result

    def check_btf(self, maps):
        data = self.get(self.byname[".BTF"])
        magic, version, flags, hdr, to, tl, so, sl = struct.unpack_from("<HBB5I", data)
        check((magic, version, flags) == (0xeb9f, 1, 0) and hdr >= 24, "BTF header")
        types = region(data, hdr + to, tl)
        strings = region(data, hdr + so, sl)
        check(strings[:1] == b"\0" and strings[-1:] == b"\0", "BTF strings")
        # BTF_KIND_VAR entries bound to the .maps DATASEC are the libbpf API.
        sections, variables, pos, tid = [], {}, 0, 0
        strides = {4: 12, 5: 12, 6: 8, 13: 8, 15: 12, 19: 12}
        while pos < tl:
            tid += 1
            name_off, info, _ = struct.unpack_from("<III", types, pos)
            kind, count = (info >> 24) & 31, info & 65535
            check(1 <= kind <= 19, f"unknown BTF kind {kind}")
            pos += 12
            size = {1: 4, 3: 12, 14: 4, 17: 4}.get(kind, count * strides.get(kind, 0))
            extra = region(types, pos, size)
            label = string(strings, name_off)
            if kind == 14:
                variables[tid] = label
            if kind == 15 and label == ".maps":
                sections.append([v[0] for v in struct.iter_unpack("<III", extra)])
            pos += size
        symbols = self.objects(".maps")
        check(len(sections) == 1 and len(sections[0]) == len(maps) == len(symbols),
              "BTF map count")
        check({variables[v] for v in sections[0]} == set(maps) == {s.name for s in symbols},
              "BTF map names")


def inspect(path, family, target):
    elf = Elf(path)
    maps = elf.records("map", family, target)
    programs = elf.records("prog", family, target)
    required = NETD if family == "netd" else OFFLOAD
    check(len(maps) == (35 if family == "netd" else 9), f"{path.name} map count {len(maps)}")
    check({k: e.fields[:2] for k, e in programs.items()} == required,
          f"{path.name} missing/extra hook or unexpected attach type")
    elf.check_btf(maps)
    bodies = elf.programs(programs, maps, target)
    if family == "netd":
        check(maps["sk_storage"].fields[0] == 24, "SK_STORAGE")
        check(maps["blocked_ports_map"].fields[4] & (1 << 10), "BPF_F_MMAPABLE")
        for name in ("local_net_note_op", "packet_trace", "loopback_access"):
            check(maps[name + "_ringbuf"].fields[0] == 27, name)
        for key in ("ingress_stats", "egress_stats"):
            helpers, refs = bodies[key]
            check({46, 47, 68, 95, 107, 125, 131, 132} <= helpers, f"missing {key} helper")
            check({"stats_map_A", "stats_map_B", "uid_owner_map", "sk_storage",
                   "local_net_access_map", "packet_trace_ringbuf",
                   "local_net_note_op_ringbuf"} <= refs, f"missing {key} map")
        check({84, 85, 86, 133} <= bodies["egress_stats"][0], "loopback lookup/cleanup helpers")
        check({"uid_owner_map", "uid_permission_map", "sk_storage"} <=
              bodies["cgroupsock_inet_create"][1], "socket permissions/firewall")
    else:
        check(maps["tether_dev_map"].fields[0] == 25, "DEVMAP_HASH")
        for name, (helpers, _) in bodies.items():
            check(23 in helpers, f"{name} missing bpf_redirect")
            if "4_" in name:
                check(125 in helpers, f"{name} missing boot clock")
    return {name: (v.pin, v.fields) for name, v in {**maps, **programs}.items()}, bodies


def compare(directory, family):
    vanilla, code = inspect(directory / (family + ".o"), family, False)
    target, backport = inspect(directory / (family + "@j706f.o"), family, True)
    check(vanilla == target, f"{family} pin, ownership, flags or ABI mismatch")
    for name, (calls, maps) in code.items():
        actual_calls, actual_maps = backport[name]
        check(calls == actual_calls, f"{name} helpers {sorted(calls ^ actual_calls)} differ")
        check(maps == actual_maps, f"{name} map dependencies {sorted(maps ^ actual_maps)} differ")
    return {"maps": len(target) - len(backport), "programs": len(backport),
            "helpers": sorted(set().union(*(v[0] for v in backport.values())))}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="folder with stock and J706F .o pairs")
    args = parser.parse_args()
    print(json.dumps({name: compare(args.directory, name) for name in ("netd", "offload")},
                     sort_keys=True))
