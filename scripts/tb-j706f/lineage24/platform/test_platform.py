# SPDX-License-Identifier: GPL-2.0-only
"""Host-only parser and source contract tests. Does not build or load BPF."""
import os
import struct
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

from check_elf import btf_map, parse
from check_source import check_properties, check_property_text, source_files, validate


def synthetic_map(kind=27, size=4096):
    # The shape of libbpf's two-field .maps declaration, without any code.
    names = b'\x00type\x00max_entries\x00test_ringbuf\x00.maps\x00'
    def type_record(key, k, v, count=0, words=()):
        return struct.pack('<III', names.index(key), (k << 24) | count, v) + b''.join(
            struct.pack('<I', n) for n in words)

    types = b''.join([
        type_record(b'', 1, 4, words=(32,)),
        type_record(b'', 3, 0, words=(1, 1, kind)),
        type_record(b'', 2, 2),
        type_record(b'', 3, 0, words=(1, 1, size)),
        type_record(b'', 2, 4),
        type_record(b'', 4, 16, 2, (names.index(b'type'), 3, 0, names.index(b'max_entries'), 5, 64)),
        type_record(b'test_ringbuf', 14, 6, words=(1,)),
        type_record(b'.maps', 15, 16, 1, (7, 0, 16)),
    ])
    return struct.pack('<HBB5I', 0xeb9f, 1, 0, 24, 0, len(types), len(types), len(names)) + types + names


class Platform(unittest.TestCase):
    @unittest.skipUnless(os.environ.get('SYSTEM_BPF'), 'set SYSTEM_BPF to pinned tree')
    def test_unmodified_loader(self):
        validate(source_files(Path(os.environ['SYSTEM_BPF'])))

    @unittest.skipUnless(os.environ.get('SYSTEM_BPF'), 'set SYSTEM_BPF to pinned tree')
    def test_strict_descriptors(self):
        src = source_files(Path(os.environ['SYSTEM_BPF']))
        for field, replacement in [('critical: true', 'critical: false'),
                                   ('allow_missing: false', 'allow_missing: true'),
                                   ('"user"', '"userdebug"'),
                                   ('if file_desc.critical', 'if !file_desc.critical')]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate({**src, 'loader/bpfloader.rs': src['loader/bpfloader.rs'].replace(
                    field, replacement)})

    def test_override_forbidden(self):
        check_property_text('# no ro.bpf.kver_override\nPRODUCT_NAME := lineage_J706F')
        with self.assertRaises(ValueError):
            check_property_text('PRODUCT_PRODUCT_PROPERTIES += ro.bpf.kver_override=invalid')
        with self.assertRaises(ValueError):
            check_property_text('setprop ro.bpf.kver_override invalid')

    def test_empty_property_dir(self):
        with TemporaryDirectory() as d, self.assertRaises(ValueError):
            check_properties(Path(d))

    def test_ringbuf_shape(self):
        self.assertEqual(btf_map(synthetic_map()), {'type': 27, 'max_entries': 4096})
        for obj in [synthetic_map(2), synthetic_map(size=2048), synthetic_map()[:-6]]:
            with self.assertRaises(ValueError):
                btf_map(obj)

    def test_reject_non_bpf(self):
        with self.assertRaises(ValueError):
            parse(bytes(64))


if __name__ == '__main__':
    unittest.main()
