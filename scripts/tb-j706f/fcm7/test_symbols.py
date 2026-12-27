# SPDX-License-Identifier: GPL-2.0-only
"""CFI symbols in the embedded kallsyms table."""
from pathlib import Path
import subprocess
import unittest


class KallsymsTest(unittest.TestCase):
    def test_type_label_requires_same_address_and_jump_symbol(self):
        script = Path(__file__).resolve().parents[2] / "kallsyms-cfi.awk"
        lines = [
            "ff10 t __typeid__foo_global_addr",
            "ff10 t foo.cfi_jt",
            "ff20 t __typeid__bar_global_addr",
            "ff20 t bar",
            "ff30 T baz.cfi_jt",
            "ff30 d __typeid__baz_data_global_addr",
            "ff30 t __typeid__baz_global_addr",
            "ff30 t baz",
            "ff30 t __typeid__unrelated",
            "ff40 t __typeid__quux_global_addr",
        ]
        checked = subprocess.run(["awk", "-f", script], input="\n".join(lines) + "\n",
                                 capture_output=True, text=True, check=True)
        self.assertEqual(checked.stdout.splitlines(),
                         [line for i, line in enumerate(lines) if i not in (0, 6)])
