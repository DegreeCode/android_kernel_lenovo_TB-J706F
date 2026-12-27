# SPDX-License-Identifier: Apache-2.0
"""Metadata fixtures only. No kernel interfaces are opened."""
from types import SimpleNamespace as NS
import struct
import unittest
import btf_fixups as fix


def fixture():
    types = bytearray()
    strings = bytearray(b"\0")

    def name(text):
        if not text:
            return 0
        n = len(strings)
        strings.extend(text.encode("ascii") + b"\0")
        return n

    def words(*values):
        return struct.pack("<%dI" % len(values), *values)

    def entry(label, kind, value, count=0, data=b""):
        types.extend(words(name(label), kind << 24 | count, value) + data)

    def members(fields):
        return b"".join(words(name(k), t, offset) for k, t, offset in fields)

    entry("int", 1, 4, data=words(32))                              # 1
    entry("long", 1, 8, data=words(64))                             # 2
    entry("", 2, 1)                                                 # 3
    entry("", 2, 2)                                                 # 4
    entry("", 3, 0, data=words(1, 1, 2))                            # 5
    entry("", 2, 5)                                                 # 6
    entry("", 4, 32, 4, members([("type", 6, 0), ("key", 3, 64),
                                 ("value", 4, 128), ("max_entries", 6, 192)]))
    entry("tether_example", 14, 7, data=words(1))                    # 8
    entry("", 3, 0, data=words(1, 1, 27))                           # 9
    entry("", 2, 9)                                                 # 10
    entry("", 3, 0, data=words(1, 1, 4096))                         # 11
    entry("", 2, 11)                                                # 12
    entry("", 4, 16, 2, members([("type", 10, 0), ("max_entries", 12, 64)]))
    entry("ring", 14, 13, data=words(1))                             # 14
    entry("____btf_map_tether_example", 4, 16, 2, members([("key", 1, 0), ("value", 2, 64)]))
    entry("____btf_map_tether_example", 14, 15, data=words(1))
    entry(".maps.tether_example", 15, 0, 1, words(16, 0, 16))
    maps_pos = 24 + len(types)
    entry(".maps", 15, 0, 2, words(14, 0, 16, 8, 0, 32))
    btf = words(0x1eb9f, 24, 0, len(types), len(types), len(strings)) + types + strings
    meta = words(2, 4, 8, 2, 0).ljust(192, b"\0") + words(27, 0, 0, 4096, 0).ljust(192, b"\0")
    sections = {n: NS(name=n, size=len(data), data=data) for n, data in
                ((".maps", bytes(48)), (".maps.tether_example", bytes(16)),
                 (".BTF", btf), (".android_maps", meta))}
    symbols = {
        ".maps": [NS(name="tether_example", value=0, size=32), NS(name="ring", value=32, size=16)],
        ".maps.tether_example": [NS(name="____btf_map_tether_example", value=0, size=16)],
        ".android_maps": [NS(name="tether_example_def", value=0, size=192),
                          NS(name="ring_def", value=192, size=192)],
    }
    return NS(byname=sections, get=lambda s: s.data, objects=lambda key: symbols[key]), maps_pos


class MetadataTest(unittest.TestCase):
    def test_offsets_sizes_kv_and_ring(self):
        elf, start = fixture()
        payload, ids = fix.prepare(elf)
        self.assertEqual(ids, {"tether_example": (1, 2), "ring": (0, 0)})
        self.assertEqual(struct.unpack_from("<7I", payload, start + 8), (48, 8, 0, 32, 14, 32, 16))
        elf.byname[".BTF"].data = payload
        self.assertEqual(fix.prepare(elf), (payload, ids))

    def test_wrong_key_size(self):
        elf, _ = fixture()
        hdr = bytearray(elf.byname[".android_maps"].data)
        struct.pack_into("<I", hdr, 4, 8)
        elf.byname[".android_maps"].data = hdr
        with self.assertRaisesRegex(ValueError, "size mismatch"):
            fix.prepare(elf)

    def test_manual_loader_does_not_sort(self):
        elf, _ = fixture()
        with self.assertRaisesRegex(ValueError, "unsorted"):
            fix.prepare(elf, manual=True)
        payload, ids = fix.prepare(elf)
        elf.byname[".BTF"].data = payload
        self.assertEqual(fix.prepare(elf, manual=True), (payload, ids))

    def test_overlap(self):
        elf, _ = fixture()
        elf.objects(".maps")[1].value = 16
        with self.assertRaisesRegex(ValueError, "overlapping"):
            fix.prepare(elf)

    def test_missing_symbol(self):
        elf, _ = fixture()
        elf.objects(".maps").pop()
        with self.assertRaisesRegex(ValueError, "missing ELF variable"):
            fix.prepare(elf)

    def test_truncated(self):
        elf, _ = fixture()
        elf.byname[".BTF"].data = elf.byname[".BTF"].data[:-1]
        with self.assertRaisesRegex(ValueError, "layout"):
            fix.prepare(elf)


if __name__ == '__main__':
    unittest.main()
