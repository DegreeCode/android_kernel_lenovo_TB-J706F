# SPDX-License-Identifier: Apache-2.0
"""Record-level fixtures for the offline ELF checker."""
import unittest

import check_elf as audit


def fixture(layout, rows, names):
    result = audit.Elf.__new__(audit.Elf)
    result.raw = b''.join(layout.pack(*row) for row in rows)
    section = '.android_maps' if layout is audit.MAP else '.android_progs'
    hdr = audit.Section(section, 1, 0, 0, 0, len(result.raw), 0, 0, 4, 0)
    result.byname = {section: hdr}
    result.sections = [hdr]
    result.syms = [audit.Symbol(name, 1, 0, 0, i * layout.size, layout.size)
                   for i, name in enumerate(names)]
    return result


def program(short, low, high, optional=0):
    pin = b'/sys/fs/bpf/netd_shared/prog_netd_'
    return (8, 0, 0, 0, low, high, optional, b'', 3700, 3701, b'', pin + short, len(pin))


class RecordTest(unittest.TestCase):
    def test_layout(self):
        self.assertEqual((audit.MAP.size, audit.PROG.size), (192, 180))
        self.assertEqual(audit.LOW, 0x040e0165)
        self.assertEqual(audit.HIGH, 0x040f0000)
        self.assertEqual((len(audit.NETD), len(audit.OFFLOAD)), (19, 8))

    def test_select_only_official(self):
        old = program(b'ingress_stats', 0, audit.BASE)
        expected = program(b'ingress_stats', audit.BASE, 6 << 24)
        obj = fixture(audit.PROG, [old, expected], ['unused_def', 'selected_def'])
        self.assertEqual(obj.records('prog', 'netd', False)['ingress_stats'].name, 'selected_def')
        with self.assertRaisesRegex(ValueError, 'selection bounds'):
            obj.records('prog', 'netd', True)

    def test_reject_weak_or_repeated_pin(self):
        record = program(b'ingress_stats', audit.LOW, audit.HIGH)
        obj = fixture(audit.PROG, [record, record], ['a_def', 'b_def'])
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            obj.records('prog', 'netd', True)
        weak = program(b'ingress_stats', audit.LOW, audit.HIGH, 1)
        obj = fixture(audit.PROG, [weak], ['a_def'])
        with self.assertRaisesRegex(ValueError, 'optional'):
            obj.records('prog', 'netd', True)

    def test_map_pin_and_flags(self):
        pin = b'/sys/fs/bpf/netd_shared/map_netd_'
        record = (2, 4, 8, 1024, 1024, 0, 3006, 0o60,
                  3700, 3701, audit.LOW, audit.HIGH, b'', pin + b'blocked_ports_map', len(pin))
        obj = fixture(audit.MAP, [record], ['blocked_ports_map_def'])
        item = obj.records('map', 'netd', True)['blocked_ports_map']
        self.assertEqual(item.fields[:5], (2, 4, 8, 1024, 1024))
        with self.assertRaises(ValueError):
            obj.records('map', 'offload', True)


if __name__ == '__main__':
    unittest.main()
