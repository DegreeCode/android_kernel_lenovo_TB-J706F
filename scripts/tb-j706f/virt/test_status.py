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


class ModuleStatus(unittest.TestCase):
    script = Path(__file__).with_name("check-modules.sh").read_text()

    def test_inventory(self):
        kit = Path(__file__).resolve().parents[1]
        sys.path.insert(0, str(kit))
        try:
            import phase4
        finally:
            sys.path.pop(0)
        paths = sorted(phase4.MODULES)
        parser = self.script.split("<<'INVENTORY'\n")[1].split("\nINVENTORY")[0]
        for inventory, valid in ((paths, True), (paths[1:], False),
                                 (paths[1:] + [paths[1]], False),
                                 (paths[1:] + ["other.ko"], False)):
            result = subprocess.run([sys.executable, "-IB", "-", str(kit), VERSION, *inventory],
                                    input=parser, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0 if valid else 1, result.stderr)
            if valid:
                self.assertEqual(int(result.stdout), len(paths))

    def test_module_status(self):
        parser = self.script.split("<<'PY'\n")[1].split("\nPY")[0]
        prefix = ("VIRT UNSIGNED rejected=ENOKEY\n"
                  f"VIRT START modules release={VERSION} count=1\nVIRT BEGIN wlan.ko\n")
        failure = ("Fail to register snoc driver\ninitcall fn [wlan] returned -22 after 5 usecs\n"
                   "VIRT MODULE wlan.ko errno=22\nVIRT DONE modules=1 loaded=0\n")
        success = "VIRT MODULE wlan.ko errno=0\nVIRT DONE modules=1 loaded=1\n"
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "order").write_text("wlan.ko\n")
            for body, status in ((success, 0), (failure, 3), (failure.partition("\n")[2], 1),
                                 (success + "Kernel panic\n", 1), ("", 1)):
                (Path(tmp) / "guest.log").write_text(prefix + body)
                result = subprocess.run([sys.executable, "-IB", "-", "0", VERSION, "1"],
                                        input=parser, cwd=tmp, text=True, capture_output=True)
                self.assertEqual(result.returncode, status, result.stderr)
                self.assertEqual("MODULES PASS" in result.stdout, status == 0)
                if status == 3:
                    self.assertIn("INCOMPLETE loaded=0 failed=1", result.stdout)
                    self.assertNotIn("UNAVAILABLE", result.stdout)
