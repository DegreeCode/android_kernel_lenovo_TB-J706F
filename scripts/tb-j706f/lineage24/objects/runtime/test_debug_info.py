# SPDX-License-Identifier: Apache-2.0
"""Isolated line-info and metadata conversion tests."""
from types import SimpleNamespace as NS
import struct
import unittest

from generate import debug_info


def fixture(final=8):
    def words(*nums):
        return struct.pack('<%dI' % len(nums), *nums)
    program = 'ingress/stats$4_14_357'
    strings = b'\0' + program.encode() + b'\0'
    btf = words(0x1eb9f, 24, 0, 0, 0, len(strings)) + strings
    functions = words(8, 1, 1, 0, 77)
    lines = words(16, 1, 2, 0, 1, 0, 1, final, 1, 0, 2)
    ext = words(0x1eb9f, 32, 0, len(functions), len(functions), len(lines), 0, 0)
    sections = {'.BTF.ext': ext + functions + lines, program: words(0xb7, 0, 0x95, 0)}
    return NS(get=lambda x: x, byname=sections), btf, program


class ExtTest(unittest.TestCase):
    def test_byte_offset_conversion(self):
        elf, btf, section = fixture()
        functions, lines = debug_info(elf, btf)
        self.assertEqual(functions, {section: 77})
        self.assertEqual(lines, {section: [(0, 1, 0, 1), (1, 1, 0, 2)]})

    def test_bad_line_offset(self):
        for offset in (0, 1, 16):
            with self.subTest(offset=offset):
                elf, btf, _ = fixture(offset)
                with self.assertRaisesRegex(ValueError, 'invalid BTF line record'):
                    debug_info(elf, btf)


if __name__ == '__main__':
    unittest.main()
