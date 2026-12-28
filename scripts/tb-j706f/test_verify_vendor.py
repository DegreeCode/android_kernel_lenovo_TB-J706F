# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the ROW init contract with synthetic, offline-only inputs."""
import unittest
from verify_vendor import ADSP, EXEC, LOADER, check_schedule

PLATFORM = """on late-init
    trigger fs
    trigger post-fs
    trigger late-fs
    trigger post-fs-data
    trigger early-boot
    trigger boot
on boot
    class_start core
"""
FSTAB = """vendor /vendor ext4 ro wait,slotselect,avb,logical,first_stage_mount
/dev/block/by-name/modem /vendor/firmware_mnt vfat ro wait,slotselect
/dev/block/by-name/dsp /vendor/dsp ext4 ro wait,slotselect
"""
BOARD = f"""on fs
    mount_all /vendor/etc/fstab.qcom --early
on late-fs
    mount_all /vendor/etc/fstab.qcom --late
on early-boot
    write {ADSP} 1
"""
DSP = "".join(f"service vendor.{name} /vendor/bin/example\n    class core\n"
              for name in ("pd_mapper", "per_mgr", "sensors.qti"))


class ScheduleTest(unittest.TestCase):
    def check(self, platform=PLATFORM, board=BOARD, fstab=FSTAB, dsp=DSP,
              exec_line=" ".join(EXEC), extra=""):
        files = {LOADER: "on early-init\n    " + exec_line,
                 "hw/init.qcom.rc": board, "init.j706f-dsp.rc": dsp, "other.rc": extra}
        return check_schedule(platform, files, fstab)

    def test_row(self):
        self.assertEqual(self.check(), ["first_stage_mount", "early-init:modprobe",
                                        "fs", "late-fs", "early-boot:adsp_request", "boot:core"])

    def test_loader(self):
        for line in ("", " ".join(EXEC).replace("exec ", "exec_background "),
                     " ".join(EXEC) + " --parallel"):
            with self.subTest(line=line), self.assertRaises(ValueError):
                self.check(exec_line=line)
        for duplicate in ("insmod /vendor/lib/modules/wlan.ko", " ".join(EXEC)):
            with self.assertRaises(ValueError):
                self.check(extra="on boot\n    " + duplicate)

    def test_boot_request(self):
        with self.assertRaises(ValueError):
            self.check(extra=f"on boot\n    write {ADSP} 1")
        for invalid in (BOARD.replace("early-boot", "init"), BOARD.replace("--late", "--early"),
                        BOARD.replace("boot 1", "boot 0")):
            with self.assertRaises(ValueError):
                self.check(board=invalid)
        with self.assertRaises(ValueError):
            self.check(dsp=DSP.replace("class core", "class late_start"))

    def test_mounts_and_triggers(self):
        for token in ("ext4 ro", "wait", "first_stage_mount", "slotselect", "firmware_mnt", "/vendor/dsp"):
            with self.subTest(token=token), self.assertRaises(ValueError):
                self.check(fstab=FSTAB.replace(token, "unexpected"))
        with self.assertRaises(ValueError):
            self.check(platform=PLATFORM.replace("trigger fs", "trigger boot"))


if __name__ == "__main__":
    unittest.main()
