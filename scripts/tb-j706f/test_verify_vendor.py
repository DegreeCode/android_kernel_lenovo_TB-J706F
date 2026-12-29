# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the ROW init contract with synthetic, offline-only inputs."""
import gzip
import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import phase4
import test_row
import verify_vendor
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

    def test_action_sources(self):
        for text in ('service extra "/vendor/bin/modprobe" wlan',
                     'service extra /vendor/bin/insmod /vendor/lib/modules/wlan.ko',
                     'service extra /vendor/bin/example\n    onrestart exec -- /vendor/bin/modprobe wlan',
                     'import /vendor/etc/extra.rc'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                self.check(extra=text)
        for cmd in (f"write {ADSP} 1", " ".join(EXEC)):
            with self.subTest(cmd=cmd), self.assertRaises(ValueError):
                self.check(platform=PLATFORM + "    " + cmd)
        platform = ("import /vendor/etc/init/hw/init.${ro.hardware}.rc\n" +
                    PLATFORM + "    write /proc/sys/kernel/modprobe disabled\n")
        self.assertEqual(self.check(platform=platform), self.check())

    def test_core_start_and_adsp_request_have_one_owner(self):
        for extra in ("on init\n    class_start core",
                      f"service other /vendor/bin/other\n    onrestart write {ADSP} 1"):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                self.check(extra=extra)

    def test_row_mount_contract(self):
        for value in ("ext4 ro wait,slotselect", "vfat ro,rw wait,slotselect",
                      "vfat ro wait,slotselect,slotselect_other"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.check(fstab=FSTAB.replace("vfat ro wait,slotselect", value))

    def test_core_services(self):
        for dsp in (DSP + "    disabled\n", DSP + DSP):
            with self.assertRaises(ValueError):
                self.check(dsp=dsp)
        self.check(dsp=DSP + "service vendor.per_proxy /vendor/bin/pm-proxy\n    disabled\n")

    def test_distinct_triggers_are_ordered_by_platform(self):
        fs, late, adsp = BOARD.split("on ")[1:]
        reordered = "on " + late + "on " + fs + "on " + adsp
        self.assertEqual(self.check(board=reordered), self.check())
        with self.assertRaises(ValueError):
            self.check(board=BOARD + "on " + fs)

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
        for source in ("modem", "dsp"):
            lines = [line.replace(",slotselect", "") if line.startswith("/dev/block/by-name/" + source)
                     else line for line in FSTAB.splitlines()]
            with self.subTest(source=source), self.assertRaises(ValueError):
                self.check(fstab="\n".join(lines))
        for token in ("ext4 ro", "wait", "first_stage_mount", "slotselect", "firmware_mnt", "/vendor/dsp"):
            with self.subTest(token=token), self.assertRaises(ValueError):
                self.check(fstab=FSTAB.replace(token, "unexpected"))
        with self.assertRaises(ValueError):
            self.check(platform=PLATFORM.replace("trigger fs", "trigger boot"))


class BundleTest(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.bundle = Path(temp.name) / "bundle"
        self.bundle.mkdir()
        self.vendor = Path(temp.name) / "vendor"
        modules = self.vendor / "lib/modules"
        modules.mkdir(parents=True)
        for path in phase4.MODULES:
            (modules / Path(path).name).write_bytes(b"module")
        (self.bundle / "signing_key.x509").write_bytes(b"public fixture")
        self.release = "4.14.357-revanta.2026.12.25"
        self.config = test_row.config("m", "m", "m") + b"".join(
            f"CONFIG_{key}=y\n".encode() for key in
            ("RD_XZ", "MODVERSIONS", "MODULES", "MODULE_UNLOAD", "MODULE_SIG_FORCE",
             "MODULE_SIG_ALL", "MODULE_SIG_SHA512", "IKCONFIG", "KALLSYMS"))

    def report(self, config):
        image = (f"Linux version {self.release} (builder@localhost)".encode() +
                 b"IKCFG_ST" + gzip.compress(config) + b"IKCFG_ED")
        (self.bundle / ".config").write_bytes(config)
        (self.bundle / "Image.gz").write_bytes(gzip.compress(image))
        (self.bundle / "SHA256SUMS").write_text(phase4.manifest(self.bundle))
        return dict(profile="row", release=self.release, image_sha256=hashlib.sha256(image).hexdigest(),
                    signatures=dict(cert_sha256="fixture", modules={p: "digest" for p in phase4.MODULES}))

    def test_vendor_cms_inventory(self):
        report = self.report(self.config)
        # Real CMS verification has separate signed ELF fixtures in test_module_signatures.
        with patch.object(verify_vendor.module_signatures, "verify_signatures",
                          return_value=report["signatures"]) as verify:
            signed = verify_vendor.check_signatures(self.bundle, self.vendor, report)
            self.assertEqual(len(signed["modules"]), len(phase4.MODULES))
            verify.assert_called_once()
            verify.return_value = dict(signed, cert_sha256="other")
            with self.assertRaisesRegex(ValueError, "signature inventory"):
                verify_vendor.check_signatures(self.bundle, self.vendor, report)

    def test_legacy_cutoff(self):
        for suffix in ("2026.12.9", "2026.12.25"):
            self.release = "4.14.357-revanta." + suffix
            report = self.report(self.config)
            with self.subTest(release=self.release), patch.object(
                    verify_vendor.module_signatures, "verify_signatures",
                    return_value=report["signatures"]):
                verify_vendor.check_signatures(self.bundle, self.vendor, report)
        for suffix in ("2026.12.26", "2026.12.100", "2027.1.1"):
            self.release = "4.14.357-revanta." + suffix
            with self.subTest(release=self.release), self.assertRaisesRegex(ValueError, "RAMOOPS"):
                verify_vendor.check_signatures(self.bundle, self.vendor, self.report(self.config))
            config = self.config + b"CONFIG_TB_J706F_RAMOOPS=y\n"
            with self.subTest(release=self.release), self.assertRaisesRegex(ValueError, "COPYING"):
                verify_vendor.check_signatures(self.bundle, self.vendor, self.report(config))

    def test_bundle_notices(self):
        for name in ("COPYING", "NOTICE"):
            (self.bundle / name).write_text(name)
        with self.assertRaisesRegex(ValueError, "TB_J706F_RAMOOPS"):
            verify_vendor.check_signatures(self.bundle, self.vendor, self.report(self.config))
        config = self.config + b"CONFIG_TB_J706F_RAMOOPS=y\n"
        report = self.report(config)
        with patch.object(verify_vendor.module_signatures, "verify_signatures",
                          return_value=report["signatures"]):
            verify_vendor.check_signatures(self.bundle, self.vendor, report)
            (self.bundle / "NOTICE").write_text("changed")
            with self.assertRaisesRegex(ValueError, "Stale kernel bundle"):
                verify_vendor.check_signatures(self.bundle, self.vendor, report)

        (self.bundle / "NOTICE").unlink()
        with self.assertRaisesRegex(ValueError, "Missing or linked NOTICE"):
            verify_vendor.check_signatures(self.bundle, self.vendor, self.report(config))

    def test_rom_config(self):
        for config in (self.config.replace(b"CONFIG_RD_XZ=y", b""),
                       self.config + b"CONFIG_CFI_PERMISSIVE=y\n",
                       self.config + b"CONFIG_TB_J706F_RAM_AUDIT=y\n",
                       self.config + b"# CONFIG_TB_J706F_RAMOOPS is not set\n",
                       self.config.replace(b"CONFIG_MODULE_SIG_FORCE=y", b"")):
            with self.assertRaisesRegex(ValueError, "configuration mismatch|CFI_PERMISSIVE|"
                                                   "MODULE_SIG_FORCE|RAM_AUDIT|RAMOOPS"):
                verify_vendor.check_signatures(self.bundle, self.vendor, self.report(config))


if __name__ == "__main__":
    unittest.main()
