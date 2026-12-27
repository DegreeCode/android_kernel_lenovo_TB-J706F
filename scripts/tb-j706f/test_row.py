# SPDX-License-Identifier: GPL-2.0-only
"""Small synthetic fixtures for the Revanta WLAN and audio build checks."""
import gzip
import hashlib
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

if __package__:
    from . import ramboot, row
else:
    import ramboot
    import row


RELEASE = "4.14.357.revanta.2026.12.3"
HARDENING = """
CC_STACKPROTECTOR_STRONG HARDENED_USERCOPY RANDOMIZE_BASE
SLAB_FREELIST_HARDENED SLAB_FREELIST_RANDOM STRICT_KERNEL_RWX
BPF_JIT_ALWAYS_ON REFCOUNT_FULL SECURITY_DMESG_RESTRICT SECURITY_PERF_EVENTS_RESTRICT
""".split()


def config(mode, audio="n"):
    lines = [f"CONFIG_{key}=y" for key in HARDENING]
    if mode != "n":
        lines.extend(f"CONFIG_{key}=y" for key in row.WLAN_DEPS)
        lines.extend([f"CONFIG_QCA_CLD_WLAN={mode}", 'CONFIG_QCA_CLD_WLAN_PROFILE="default"'])
    if mode == "y":
        lines.append("CONFIG_QCA_CLD_WLAN_AUTOSTART=y")
    if audio != "n":
        lines.extend(f"CONFIG_{key}=y" for key in row.AUDIO_DEPS)
        lines.append(f"CONFIG_TB_J706F_AUDIO={audio}")
        lines.append("CONFIG_IKHEADERS=m" if audio == "y" else "CONFIG_IKHEADERS=y")
    return "\n".join(lines).encode() + b"\n"


class RevantaTest(unittest.TestCase):
    def test_kbuild_selects_snoc_sources(self):
        # Parse the real Kbuild from a separate object directory. No compiler
        # or Kconfig binaries are needed for this source selection check.
        makefile = """
ARCH := arm64
MODNAME :=
src := drivers/staging/qcacld-3.0
include $(srctree)/arch/arm64/configs/vendor/pearl_row_wifi-perf_defconfig
CONFIG_QCA_CLD_WLAN_PROFILE := "default"
include $(srctree)/$(src)/Kbuild
$(info target=$(obj-$(CONFIG_QCA_CLD_WLAN)))
$(info flags=$(cppflags-y))
$(info tag=$(CONFIG_BUILD_TAG))
$(info objects=$(wlan-y))
check: ;
"""
        for mode in ("y", "m"):
            with self.subTest(mode=mode), TemporaryDirectory() as out:
                result = subprocess.run(
                    ["make", "-s", "-f", "-", "check", f"srctree={row.ROOT}",
                     f"CONFIG_QCA_CLD_WLAN={mode}", "WLAN_CFG_OVERRIDE="],
                    cwd=out, input=makefile, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                selected = dict(line.split("=", 1) for line in result.stdout.splitlines())
                self.assertEqual(selected["target"], "wlan.o")
                flags = set(selected["flags"].split())
                self.assertTrue({"-DHIF_SNOC", "-DHELIUMPLUS", "-DCONFIG_PLD_SNOC_ICNSS",
                                 "-DWLAN_OPEN_SOURCE"} <= flags)
                self.assertFalse({"-DHIF_PCI", "-DHIF_USB", "-DHIF_SDIO",
                                  "-DCONFIG_WLAN_DEBUG_CRASH_INJECT"} & flags)
                self.assertNotEqual(selected["tag"], "y")
                root = row.ROOT / "drivers/staging/qcacld-3.0"
                objects = selected["objects"].split()
                self.assertIn("core/hdd/src/wlan_hdd_main.o", objects)
                self.assertTrue(any(o.startswith("../qca-wifi-host-cmn/") for o in objects))
                self.assertTrue((root / "../fw-api/fw/wmi_unified.h").is_file())
                for obj in objects:
                    self.assertTrue((root / obj).with_suffix(".c").is_file(), obj)

    def fixture(self, mode, audio="n"):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        out = Path(tmp.name)
        boot = out / "arch/arm64/boot"
        boot.mkdir(parents=True)
        data = config(mode, audio)
        image = (bytes(56) + b"ARM\x64Linux version " + RELEASE.encode() + b" test\0"
                 + b"IKCFG_ST" + gzip.compress(data) + b"IKCFG_ED")
        modules = sorted(row.REVANTA_MODULES)
        if mode == "y":
            image += row.WLAN_VERSION
            (out / "System.map").write_bytes(b"ffff800011110000 t hdd_module_init\n"
                                             b"ffff800011111000 t __initcall_hdd_module_init7\n")
        elif mode == "m":
            modules.append(row.WLAN_MODULE)
        if audio == "y":
            modules.append(row.KHEADERS_MODULE)
            with (out / "System.map").open("a") as symbols:
                for i, (name, level) in enumerate(row.AUDIO_INIT):
                    symbols.write(f"{0x1800 - i * 8:x} t {name}\n")
                    symbols.write(f"{0x2000 + i * 8:x} t __initcall_{name}{level}\n")
        elif audio == "m":
            modules.extend(sorted(row.AUDIO_MODULES))
        (boot / "Image").write_bytes(image)
        (boot / "Image.gz").write_bytes(gzip.compress(image))
        (out / "modules.order").write_text("".join(f"kernel/{name}\n" for name in modules))
        for name in modules:
            module = out / name
            module.parent.mkdir(parents=True, exist_ok=True)
            version = row.WLAN_VERSION if name == row.WLAN_MODULE else b""
            module.write_bytes(b"vermagic=" + RELEASE.encode() + b" SMP\0name="
                               + module.stem.encode() + b"\0" + version)
        return out

    def test_profiles(self):
        self.assertEqual(len(row.REVANTA_MODULES), 11)
        for mode in ("n", "y", "m"):
            with self.subTest(mode=mode):
                row.check_revanta_config(config(mode), mode)
                row.kernel_image(self.fixture(mode), config(mode), RELEASE, mode)

    def test_config_mismatch(self):
        row.check_revanta_config(config("n") + b"# CONFIG_QCA_CLD_WLAN is not set\n")
        with self.assertRaisesRegex(ValueError, "CONFIG_QCA_CLD_WLAN"):
            row.check_revanta_config(config("y"))
        with self.assertRaisesRegex(ValueError, "CONFIG_QCA_CLD_WLAN"):
            row.check_revanta_config(config("m"), "y")
        with self.assertRaisesRegex(ValueError, "profile"):
            row.check_revanta_config(config("m").replace(b"default", b"other"), "m")
        with self.assertRaisesRegex(ValueError, "AUTOSTART"):
            row.check_revanta_config(config("y").replace(b"AUTOSTART=y", b"AUTOSTART=n"), "y")
        for dep in row.WLAN_DEPS:
            with self.subTest(dep=dep), self.assertRaisesRegex(ValueError, dep):
                row.check_revanta_config(config("y").replace(f"CONFIG_{dep}=y".encode(), b""), "y")

    def test_missing_duplicate_and_misplaced_modules(self):
        out = self.fixture("m")
        order = out / "modules.order"
        original = order.read_text()
        for replacement in ("", "kernel/other/wlan.ko\n", "kernel/../wlan.ko\n",
                            f"kernel/{row.WLAN_MODULE}\n" * 2):
            with self.subTest(replacement=replacement), self.assertRaisesRegex(ValueError, "module"):
                order.write_text(original.replace(f"kernel/{row.WLAN_MODULE}\n", replacement))
                row.kernel_image(out, config("m"), RELEASE, "m")
        order.write_text(original.split("\n", 1)[1])
        with self.assertRaisesRegex(ValueError, "Missing modules"):
            row.kernel_image(out, config("m"), RELEASE, "m")

    def test_wrong_module_version_or_vermagic(self):
        out = self.fixture("m")
        module = out / row.WLAN_MODULE
        original = module.read_bytes()
        for marker in (row.WLAN_VERSION, RELEASE.encode(), b"name=wlan"):
            module.write_bytes(original.replace(marker, b"unknown"))
            with self.subTest(marker=marker), self.assertRaisesRegex(ValueError, "wlan.ko"):
                row.kernel_image(out, config("m"), RELEASE, "m")

    def test_builtin_requires_version_and_symbol(self):
        out = self.fixture("y")
        symbols = out / "System.map"
        original = symbols.read_bytes()
        for wrong in (original.replace(b"init7", b"init6"), original * 2,
                      b"ffff800011110000 t wlan_boot_cb_unrelated\n"):
            symbols.write_bytes(wrong)
            with self.assertRaisesRegex(ValueError, "symbol"):
                row.kernel_image(out, config("y"), RELEASE, "y")
        symbols.write_bytes(original)
        boot = out / "arch/arm64/boot"
        image = (boot / "Image").read_bytes().replace(row.WLAN_VERSION, b"other")
        (boot / "Image").write_bytes(image)
        (boot / "Image.gz").write_bytes(gzip.compress(image))
        with self.assertRaisesRegex(ValueError, "version"):
            row.kernel_image(out, config("y"), RELEASE, "y")

    def test_stale_wlan_module(self):
        out = self.fixture("n")
        module = out / row.WLAN_MODULE
        module.parent.mkdir(parents=True)
        module.touch()
        with self.assertRaisesRegex(ValueError, "Stale"):
            row.kernel_image(out, config("n"), RELEASE)

    def test_audio_profiles(self):
        self.assertEqual(len(row.AUDIO_MODULES), 30)
        for wlan, audio in (("y", "y"), ("m", "m")):
            with self.subTest(wlan=wlan, audio=audio):
                out = self.fixture(wlan, audio)
                data = config(wlan, audio)
                row.check_revanta_config(data, wlan, audio)
                row.kernel_image(out, data, RELEASE, wlan, audio)

    def test_audio_kbuild(self):
        makefile = """
src := techpack/audio
include $(srctree)/$(src)/Kbuild
modules := $(obj-$(CONFIG_TB_J706F_AUDIO))
$(info modules=$(modules))
$(info objects=$(foreach m,$(modules),$($(m:.o=-y))))
check: ;
"""
        for mode in ("y", "m"):
            with self.subTest(audio=mode), TemporaryDirectory() as out:
                result = subprocess.run(
                    ["make", "-s", "-f", "-", "check", f"srctree={row.ROOT}",
                     f"CONFIG_TB_J706F_AUDIO={mode}"],
                    cwd=out, input=makefile, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                selected = dict(line.split("=", 1) for line in result.stdout.splitlines())
                names = selected["modules"].split()
                self.assertEqual(len(names), 30)
                self.assertEqual({f"techpack/audio/{name[:-2]}.ko" for name in names},
                                 row.AUDIO_MODULES)
                order = ["q6_notifier_dlkm.o", "apr_dlkm.o", "adsp_loader_dlkm.o",
                         "q6_dlkm.o", "machine_dlkm.o"]
                self.assertEqual([m for m in names if m in order], order)
                objects = selected["objects"].split()
                self.assertIn("dsp/adsp-loader.o", objects)
                self.assertEqual(len(objects), len(set(objects)))
                for obj in objects:
                    self.assertTrue((row.ROOT / "techpack/audio" / obj).with_suffix(".c").is_file(), obj)

    def test_audio_config(self):
        for audio in ("y", "m"):
            data = config("y", audio)
            with self.assertRaisesRegex(ValueError, "TB_J706F_AUDIO"):
                row.check_revanta_config(data, "y")
            with self.assertRaisesRegex(ValueError, "IKHEADERS"):
                row.check_revanta_config(data.replace(b"IKHEADERS", b"IGNORED"), "y", audio)
            for dep in row.AUDIO_DEPS:
                with self.subTest(dep=dep), self.assertRaisesRegex(ValueError, dep):
                    row.check_revanta_config(data.replace(f"CONFIG_{dep}=y".encode(), b""), "y", audio)

    def test_audio_initcall_order_and_levels(self):
        out = self.fixture("y", "y")
        data = config("y", "y")
        path = out / "System.map"
        original = path.read_bytes()
        for wrong in (original.replace(b"audio_pdr_subsys_init4", b"audio_pdr_subsys_init6"),
                      original.replace(b"audio_pdr_late_init7", b"audio_pdr_late_init6"),
                      original.replace(b"adsp_loader_init6", b"missing"),
                      original.replace(b"2010 t", b"202e t"),
                      original + b"3000 t __initcall_apr_driver_init6\n"):
            path.write_bytes(wrong)
            with self.assertRaisesRegex(ValueError, "audio initcall"):
                row.kernel_image(out, data, RELEASE, "y", "y")

    def test_audio_module_identity_and_list(self):
        out = self.fixture("m", "m")
        data = config("m", "m")
        module = out / "techpack/audio/adsp_loader_dlkm.ko"
        module.write_bytes(module.read_bytes().replace(b"name=adsp_loader_dlkm", b"name=apr_dlkm"))
        with self.assertRaisesRegex(ValueError, "adsp_loader_dlkm"):
            row.kernel_image(out, data, RELEASE, "m", "m")
        order = out / "modules.order"
        order.write_text(order.read_text().replace("kernel/techpack/audio/adsp_loader_dlkm.ko\n", ""))
        with self.assertRaisesRegex(ValueError, "Missing modules"):
            row.kernel_image(out, data, RELEASE, "m", "m")


class RamBootTest(unittest.TestCase):
    def test_exact_stock_and_recompression(self):
        with TemporaryDirectory() as tmp:
            image = Path(tmp) / "Image"
            image.write_bytes(bytes(5000))
            # A stored DEFLATE block exceeds this fixture's one-page gap.
            image.with_suffix(".gz").write_bytes(gzip.compress(image.read_bytes(), compresslevel=0))
            page = 4096
            header = bytearray(page)
            header[:8] = b"ANDROID!"
            ramdisk = gzip.compress(b"original ramdisk")
            struct.pack_into("<4I", header, 8, 1, page, len(ramdisk), 2 * page)
            struct.pack_into("<2I", header, 36, page, 2)
            stock = bytes(header) + b"K".ljust(page, b"\0") + ramdisk.ljust(page, b"\0")
            with self.assertRaisesRegex(ValueError, "S630601"):
                ramboot.pack(stock, image, b"dtb")
            compressed = gzip.compress(image.read_bytes())
            with patch.object(row, "BOOT_HASH", hashlib.sha256(stock).hexdigest()), \
                    patch.object(subprocess, "check_output", return_value=compressed) as compressor:
                packed = ramboot.pack(stock, image, b"dtb")
                self.assertEqual(len(packed), 4 * page)
                self.assertEqual(packed[page:page + len(compressed)], compressed)
                self.assertEqual(packed[2 * page:3 * page], stock[2 * page:3 * page])
                self.assertEqual(packed[3 * page:].rstrip(b"\0"), b"dtb")
                self.assertEqual(struct.unpack_from("<I", packed, 8)[0], len(compressed))
                self.assertEqual(struct.unpack_from("<I", packed, 1648)[0], 3)
                compressor.return_value = gzip.compress(b"wrong kernel")
                with self.assertRaisesRegex(ValueError, "differs"):
                    ramboot.pack(stock, image, b"dtb")
                compressor.return_value = bytes(page + 1)
                with self.assertRaisesRegex(ValueError, "spacing"):
                    ramboot.pack(stock, image, b"dtb")


if __name__ == "__main__":
    unittest.main()
