# SPDX-License-Identifier: Apache-2.0
"""Relocate native BTF v1 for the two private Connectivity objects.

The caller validates the pinned ELF contract first. This pass fills DATASEC
sizes and symbol offsets as NetBpfLoad and libbpf do. All original type IDs,
VAR records, function linkage and string offsets survive unchanged.
"""
import struct
from collections import namedtuple


_HEADER = struct.Struct("<HBB5I")
_RECORD = struct.Struct("<III")
_TYPE = namedtuple("_TYPE", "name kind size start length")
_ARRAY, _STRUCT, _VAR, _DATASEC = 3, 4, 14, 15
_QUALIFIERS = (8, 9, 10, 11)
_EXTRA = {1: 4, 3: 12, 14: 4}
_STRIDE = {4: 12, 5: 12, 6: 8, 13: 8, 15: 12}


def _require(value, message):
    if not value:
        raise ValueError(message)


class _Btf:
    def __init__(self, payload):
        self.raw = bytearray(payload)
        _require(len(payload) >= _HEADER.size, "truncated BTF")
        magic, version, flags, hdr, off, size, strings, n = _HEADER.unpack_from(payload)
        _require((magic, version, flags) == (0xeb9f, 1, 0), "expected BTF version 1")
        _require(hdr == _HEADER.size and off == 0 and size == strings and
                 hdr + strings + n == len(payload), "unexpected BTF layout")
        _require(0 < n <= 65536, "BTF string table exceeds the backport limit")
        self.strings = payload[hdr + strings:]
        _require(self.strings[0] == self.strings[-1] == 0, "invalid BTF strings")
        self.types = [None]  # BTF type ID 0 denotes void.
        pos, end = hdr + off, hdr + off + size
        while pos < end:
            _require(pos + 12 <= end, "truncated BTF type")
            label, info, value = _RECORD.unpack_from(payload, pos)
            kind, count = (info >> 24) & 31, info & 65535
            _require(1 <= kind <= 15 and not info & 0x60ff0000,
                     f"unsupported BTF kind or reserved bits: {kind}")
            length = _EXTRA.get(kind, count * _STRIDE.get(kind, 0))
            _require(pos + 12 + length <= end, "truncated BTF payload")
            _require(len(self.types) <= 65535, "too many BTF types")
            self.types.append(_TYPE(self.name(label), kind, value, pos + 12, length))
            pos += 12 + length

    def name(self, offset):
        _require(0 <= offset < len(self.strings), "invalid BTF name offset")
        return self.strings[offset:self.strings.index(b"\0", offset)].decode("ascii")

    def get(self, tid):
        _require(0 < tid < len(self.types), f"invalid BTF type ID {tid}")
        return self.types[tid]

    def resolve(self, tid):
        seen = set()
        while self.get(tid).kind in _QUALIFIERS:
            _require(tid not in seen, "cyclic type modifiers")
            seen.add(tid)
            tid = self.get(tid).size
        return self.get(tid)

    def sizeof(self, tid):
        multiplier, seen = 1, set()
        t = self.resolve(tid)
        while t.kind == _ARRAY:
            _require(t not in seen, "cyclic map type")
            seen.add(t)
            tid, _, count = _RECORD.unpack_from(self.raw, t.start)
            multiplier *= count
            _require(0 < multiplier < 1 << 32, "invalid map array size")
            t = self.resolve(tid)
        _require(t.kind in (1, 2, 4, 5, 6), "invalid map element")
        return multiplier * (8 if t.kind == 2 else t.size)

    def members(self, tid):
        typedef = self.resolve(tid)
        _require(typedef.kind == _STRUCT, "map declaration must use a struct")
        result = {}
        for pos in range(typedef.start, typedef.start + typedef.length, 12):
            name, member, _ = _RECORD.unpack_from(self.raw, pos)
            key = self.name(name)
            _require(key and key not in result, "invalid map member")
            result[key] = member
        return result

    def relocate(self, elf, manual):
        sections = {}
        for sec in self.types[1:]:
            if sec.kind != _DATASEC:
                continue
            name = sec.name
            _require(name in elf.byname and name not in sections, f"unknown/duplicate DATASEC {name}")
            size = elf.byname[name].size
            _require(0 < size < 1 << 32 and sec.size in (0, size), f"invalid size of {name}")
            struct.pack_into("<I", self.raw, sec.start - 4, size)
            records = []
            symbols = {}
            for sym in elf.objects(name):
                _require(sym.name not in symbols, f"duplicate ELF variable {sym.name}")
                symbols[sym.name] = sym
            for pos in range(sec.start, sec.start + sec.length, 12):
                tid, off, length = _RECORD.unpack_from(self.raw, pos)
                var = self.get(tid)
                _require(var.kind == _VAR, f"non-VAR in {name}")
                linkage, = struct.unpack_from("<I", self.raw, var.start)
                _require(linkage in (0, 1), f"unexpected variable linkage for {var.name}")
                if linkage == 1:
                    _require(var.name in symbols, f"missing ELF variable {var.name}")
                    sym = symbols[var.name]
                    _require(sym.size == length, f"ELF size mismatch for {var.name}")
                    if not manual and sec.size:
                        _require(off == sym.value, f"stale linked DATASEC offset for {var.name}")
                    off = sym.value
                _require(length > 0 and off + length <= size, f"bad extent for {var.name}")
                records.append((off, tid, length))
            # A kernel DATASEC requires increasing, non-overlapping extents.
            previous = 0
            declarations = {}
            # libbpf sorts, whereas NetBpfLoad's manual offload loader
            # passes the original order on to the kernel.
            if not manual:
                records.sort()
            for i, (offset, tid, length) in enumerate(records):
                var = self.get(tid)
                _require(var.name not in declarations and offset >= previous,
                         f"unsorted, duplicate or overlapping BTF variable in {name}")
                _RECORD.pack_into(self.raw, sec.start + i * 12, tid, offset, length)
                declarations[var.name] = var.size
                previous = offset + length
            sections[name] = declarations
        return sections

    def map_types(self, name, declarations, spec):
        kind, keysize, valuesize, entries, flags = spec
        field_types = self.members(declarations[".maps"][name])
        fields = {}
        for label, tid in field_types.items():
            pointer = self.resolve(tid)
            _require(pointer.kind == 2, f"expected map declaration pointer for {name}.{label}")
            fields[label] = pointer.size
        for label, expected in (("type", kind), ("max_entries", entries), ("map_flags", flags)):
            if label == "map_flags" and not flags and label not in fields:
                continue
            _require(label in fields, f"missing BTF field {name}.{label}")
            array = self.resolve(fields[label])
            _require(array.kind == _ARRAY and
                     _RECORD.unpack_from(self.raw, array.start)[2] == expected,
                     f"map metadata mismatch for {name}.{label}")
        # The offload loader never supplies key/value IDs for DEVMAP_HASH.
        # RINGBUF has neither key nor value.
        if kind == 27:
            _require(keysize == valuesize == 0 and not {"key", "value"} & fields.keys(),
                     f"unexpected ring buffer key/value in {name}")
            return 0, 0
        _require("key" in fields and "value" in fields, f"missing BTF key/value for {name}")
        ids = (fields["key"], fields["value"])
        _require(tuple(self.sizeof(tid) for tid in ids) == (keysize, valuesize),
                 f"map key/value size mismatch for {name}")
        if kind == 25:
            return 0, 0
        # Android's second representation is a by-value key/value pair.
        # The non-libbpf offload path uses its IDs directly.
        pair = declarations.get(".maps." + name, {}).get("____btf_map_" + name)
        if pair is not None:
            kv = self.members(pair)
            _require(list(kv) == ["key", "value"], f"invalid Android BTF pair for {name}")
            pair_ids = (kv["key"], kv["value"])
            _require(tuple(map(self.resolve, pair_ids)) == tuple(map(self.resolve, ids)),
                     f"Android and libbpf map types disagree for {name}")
            if name.startswith("tether_"):
                return pair_ids
        elif name.startswith("tether_"):
            raise ValueError(f"missing Android BTF pair for {name}")
        return ids


def prepare(elf, *, manual=False):
    """Return relocated .BTF bytes and key/value ID pairs by short map name."""
    _require(all(name in elf.byname for name in (".BTF", ".maps", ".android_maps")),
             "missing map sections")
    btf = _Btf(elf.get(elf.byname[".BTF"]))
    sections = btf.relocate(elf, manual)
    _require(".maps" in sections and sections[".maps"], "missing .maps DATASEC")
    metadata = elf.get(elf.byname[".android_maps"])
    result = {}
    for sym in elf.objects(".android_maps"):
        name = sym.name.removesuffix("_def")
        _require(name in sections[".maps"] and name not in result and sym.name == name + "_def",
                 f"unexpected Android map {sym.name}")
        _require(sym.size == 192 and sym.value + sym.size <= len(metadata), "bad map record")
        result[name] = btf.map_types(name, sections, struct.unpack_from("<5I", metadata, sym.value))
    _require(result.keys() == sections[".maps"].keys(), "map inventory mismatch")
    return bytes(btf.raw), result
