# SPDX-License-Identifier: GPL-2.0-only
"""Host-only checks for the modular deployment rules."""
import gzip
import io
import tarfile
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

if __package__:
    from . import module_order, phase4, row, test_row
else:
    import module_order
    import phase4
    import row
    import test_row


class Phase4Test(unittest.TestCase):
    def test_embedded_header_metadata(self):
        def archive(**metadata):
            result = io.BytesIO()
            with tarfile.open(fileobj=result, mode="w:xz") as tar:
                entry = tarfile.TarInfo("include/linux/example.h")
                for key, value in metadata.items():
                    setattr(entry, key, value)
                tar.addfile(entry)
            return result.getvalue()

        clean = archive()
        phase4.check_kheaders(b"Image" + clean, clean)
        with self.assertRaisesRegex(ValueError, "mismatch"):
            phase4.check_kheaders(b"Image", clean)
        for key, value in (("uid", 1), ("gid", 1), ("uname", "root"),
                           ("gname", "root"), ("mtime", 1)):
            data = archive(**{key: value})
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "kheaders"):
                phase4.check_kheaders(data, data)

    def test_profile_identity(self):
        self.assertEqual(len(row.ZUI12_OVERLAYS), 32)
        self.assertEqual(set(row.ZUI12_OVERLAYS), set(row.OVERLAYS))
        self.assertNotEqual(row.ZUI12_TABLE_HASH, row.TABLE_HASH)
        enabled = b"CONFIG_TB_J706F_ZUI12=y"
        row.check_profile(b"", "row", "revanta")
        row.check_profile(enabled, "zui12", "revanta-zui12")
        for config, profile, release in [(enabled, "row", "revanta"),
                                         (enabled, "zui12", "revanta"),
                                         (b"", "zui12", "revanta-zui12"),
                                         (b"", "row", "revanta-zui12")]:
            with self.assertRaises(ValueError):
                row.check_profile(config, profile, release)

    def test_production_config(self):
        base = test_row.config("m", "m", "m") + b"".join(
            f"CONFIG_{key}=y\n".encode() for key in
            ("MODVERSIONS", "MODULES", "MODULE_UNLOAD", "MODULE_SIG_FORCE",
             "MODULE_SIG_ALL", "MODULE_SIG_SHA512", "IKCONFIG", "KALLSYMS"))
        config = base + b"CONFIG_TB_J706F_RAMOOPS=y\n"
        phase4.check_production_config(config, test_row.RELEASE, "row")
        for bad in (base, base + b"CONFIG_TB_J706F_RAMOOPS=m\n"):
            with self.assertRaisesRegex(ValueError, "TB_J706F_RAMOOPS"):
                phase4.check_production_config(bad, test_row.RELEASE, "row")
        with self.assertRaisesRegex(ValueError, "TB_J706F_RAM_AUDIT"):
            phase4.check_production_config(config + b"CONFIG_TB_J706F_RAM_AUDIT=y\n",
                                           test_row.RELEASE, "row")

    def test_package_notices(self):
        kit = Path(__file__).resolve().parent
        with TemporaryDirectory() as tmp:
            out = Path(tmp)
            dest = out / "phase4"
            stage = out / "modinst/lib/modules" / test_row.RELEASE
            for path in (stage / "modules.alias", stage / "modules.softdep",
                         out / ".config", out / "certs/signing_key.x509", out / "modules.order",
                         out / "row-trees/base-trees.bin", out / "row-trees/overlay-table.bin",
                         out / "arch/arm64/boot/Image"):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"fixture")
            (out / "arch/arm64/boot/Image.gz").write_bytes(gzip.compress(b"fixture"))
            plan = {"order": [], "autoload": [], "dependencies": {}}
            phase4.write_package(out, dest, "row", test_row.RELEASE, plan, {}, {})
            listing = (dest / "SHA256SUMS").read_text()
            self.assertEqual(listing, phase4.manifest(dest))
            for source in (kit.parents[1] / "COPYING", kit / "NOTICE"):
                self.assertEqual((dest / source.name).read_bytes(), source.read_bytes())
                self.assertIn(f"{phase4.sha(source)}  {source.name}\n", listing)

    def test_invalid_package_notices(self):
        for name in ("COPYING", "NOTICE"):
            for problem in ("empty", "private", "directory", "symlink", "missing"):
                with self.subTest(name=name, problem=problem), TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    kit = root / "scripts/tb-j706f"
                    kit.mkdir(parents=True)
                    for path in (root / "COPYING", kit / "NOTICE"):
                        if path.name != name:
                            path.write_bytes(b"valid")
                        elif problem == "empty":
                            path.touch()
                        elif problem == "private":
                            path.write_bytes(b"pearl_boot_audit")
                        elif problem == "directory":
                            path.mkdir()
                        elif problem == "symlink":
                            (root / "target").write_bytes(b"valid")
                            path.symlink_to(root / "target")
                    with patch.object(phase4, "__file__", str(kit / "phase4.py")), self.assertRaisesRegex(
                            ValueError, name):
                        phase4.write_package(root, root / "phase4", "row", test_row.RELEASE, {}, {}, {})
                    self.assertFalse((root / "phase4" / name).exists())

    def test_payload_policy(self):
        phase4.scan(b"Linux version 4.14.357", "test")
        with self.assertRaisesRegex(ValueError, "isolation"):
            phase4.scan(b"\0parm=solo:test\0", "cirrus_cs35l41.ko")
        for data in (b"/home/" + b"example", b"ro.serialno=" + b"fixture",
                     b"pearl_boot_audit", b"cirrus_cs35l41.solo\0"):
            with self.assertRaises(ValueError):
                phase4.scan(data, "test")

    def test_kmod_null_fields(self):
        path = Path("mpq-dmx-hw-plugin.ko")
        data = b"name=mpq_dmx_hw_plugin\0depends=mpq-adapter\0"
        with patch.object(module_order.subprocess, "check_output", return_value=data):
            self.assertEqual(module_order._modinfo(path, path.name),
                             ("mpq_dmx_hw_plugin", ["mpq-adapter"], [], []))
        self.assertNotEqual(module_order._name_key("mpq-adapter.lto"),
                            module_order._name_key("mpq-adapter"))

    def test_packaged_image(self):
        with TemporaryDirectory() as temp:
            boot = Path(temp)
            (boot / "Image").write_bytes(b"arm64")
            compressed = gzip.compress(b"arm64")
            (boot / "Image.gz").write_bytes(compressed)
            target = boot / "packed.gz"
            with patch.object(phase4, "KERNEL_SPACE", len(compressed)):
                phase4.package_image(boot, target)
                self.assertEqual(target.read_bytes(), compressed)
                (boot / "Image").write_bytes(b"mismatch")
                with self.assertRaisesRegex(ValueError, "Image changed"):
                    phase4.package_image(boot, target)
            with patch.object(phase4, "KERNEL_SPACE", 1), patch.object(
                    phase4.subprocess, "run",
                    side_effect=lambda *args, **kw: kw["stdout"].write(compressed)):
                with self.assertRaisesRegex(ValueError, "overlaps"):
                    phase4.package_image(boot, target)

    def test_import_crc(self):
        symbols = {"module_layout": (1, "vmlinux"), "foo": (2, "driver/mod-name.lto")}
        with patch.object(phase4, "run", return_value="0x1 module_layout\n0x2 foo\n"):
            self.assertEqual(phase4.check_imports(Path("unit.ko"), symbols),
                             (2, {"mod_name"}))
            symbols["foo"] = (3, "vmlinux")
            with self.assertRaisesRegex(ValueError, "CRC"):
                phase4.check_imports(Path("unit.ko"), symbols)
        with patch.object(phase4, "run", return_value=""):
            with self.assertRaisesRegex(ValueError, "module_layout"):
                phase4.check_imports(Path("unit.ko"), symbols)

    def test_init_order(self):
        audio = sorted(row.AUDIO_MODULES | row.AMP_MODULES)
        def move(name, first=False):
            item = next(x for x in audio if phase4.modname(x) == name)
            audio.remove(item)
            audio.insert(0 if first else len(audio), item)
        move("apr_dlkm", True)
        move("cirrus_wm_adsp", True)
        move("machine_dlkm")
        plan = {"order": audio + sorted(phase4.MODULES - set(audio)),
                "dependencies": {k: [] for k in phase4.MODULES},
                "autoload": audio}
        phase4.check_order(plan)
        move("machine_dlkm", True)
        with self.assertRaisesRegex(ValueError, "must precede"):
            phase4.check_order(plan)
        move("machine_dlkm")
        plan["dependencies"][audio[0]] = [row.WLAN_MODULE]
        with self.assertRaisesRegex(ValueError, "late dependency"):
            phase4.check_order(plan)

    def test_metadata(self):
        plan = {"order": ["a.ko", "b.ko", "c.ko"], "autoload": ["a.ko", "b.ko"]}
        checks = {k: {"resolved": plan["order"][:i + 1]} for i, k in enumerate(plan["order"])}
        files = phase4.vendor_metadata(plan, checks)
        self.assertEqual(files["modules.load"], "a\nb\n")
        self.assertEqual(files["modules.dep"].splitlines()[-1],
                         "/vendor/lib/modules/c.ko: /vendor/lib/modules/b.ko /vendor/lib/modules/a.ko")

    def test_reject_changed_staging(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            expected, actual = root / "expected", root / "actual"
            for path in (expected, actual):
                path.mkdir()
                (path / "modules.load").write_text("a\nb\n")
                (path / "SHA256SUMS").write_text(phase4.manifest(path))
            phase4.compare_packages(actual, expected)
            (actual / "modules.load").write_text("b\na\n")
            (actual / "SHA256SUMS").write_text(phase4.manifest(actual))
            with self.assertRaises(ValueError):
                phase4.compare_packages(actual, expected)
            (actual / "extra").symlink_to("modules.load")
            with self.assertRaises(ValueError):
                phase4.manifest(actual)
