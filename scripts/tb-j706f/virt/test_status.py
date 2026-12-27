# SPDX-License-Identifier: GPL-2.0-only
"""Synthetic guest serial transcript checks only. No kernel or device use."""
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest

VERSION = "4.14.357.revanta.2026.12.15"
CHECK = Path(__file__).with_name("check-ramoops.sh")
PARSER = CHECK.read_text().split("<<'PY'\n", 1)[1].split("\nPY\n")[0]
AUDIT = "[   0.131] pearl-audit release=" + VERSION + " stage="
PARAM = "[   0.150] ramoops: using module parameters\n"


def transcript(mode):
    chunk = AUDIT + "early\n" + (PARAM if mode == "params" else "")
    chunk += AUDIT + "late\nVIRT START ramoops\n"
    return (chunk + "VIRT RAMOOPS fresh=1 seeded=1\n" + chunk +
            "VIRT PASS ramoops prior=1 early=1 late=1 order=1\n")


class TestStatus(unittest.TestCase):
    def check(self, text, mode, expected=False, status=0):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "serial.log").write_text(text)
            run = subprocess.run([sys.executable, "-B", "-", str(status), VERSION, mode],
                                 input=PARSER, capture_output=True, text=True, cwd=tmp)
            self.assertEqual(run.returncode, 0 if expected else 1, run.stderr)
            self.assertNotIn(VERSION, run.stdout)
            self.assertNotIn("record to omit", run.stdout)

    def test_modes(self):
        for mode in ("dt", "params"):
            good = transcript(mode)
            self.check(good, mode, True)
            self.check(good + "WARNING: CPU: 1 at ../../k/drivers/soc/qcom/"
                       "socinfo.c:1835 socinfo_init+0x10\n", mode, True)
            self.check(good, "params" if mode == "dt" else "dt")
            self.check(good, mode, status=124)
            self.check(good.replace(VERSION, "4.14.357.revanta.2026.12.14"), mode)
            self.check(good.replace("early", "other"), mode)
            self.check(good.replace("late", "other"), mode)
            self.check(good.replace("VIRT PASS", "VIRT FAIL"), mode)
            self.check(good.replace("seeded=1", "seeded=0"), mode)
            self.check(good + "Kernel panic\n", mode)
            self.check(good + "WARNING: CPU: other record to omit\n", mode)
