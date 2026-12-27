# SPDX-License-Identifier: GPL-2.0-only
"""Small synthetic fixtures for the Revanta WLAN, audio and amplifier checks."""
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


def config(mode, audio="n", amps="n"):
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
    if amps != "n":
        lines += [f"CONFIG_SND_SOC_CS35L41={amps}", f"CONFIG_SND_SOC_CS35L41_I2C={amps}"]
    return "\n".join(lines).encode() + b"\n"


class IsolationTest(unittest.TestCase):
    marker = b"cirrus_cs35l41.solo\0"

    def test_isolation_is_limited_to_one_extra_argument(self):
        original = bytearray(4096)
        original[64:70] = b"ro foo"
        for speaker in range(1, 5):
            header = original.copy()
            ramboot.isolate(header, self.marker, speaker)
            expected = b"ro foo cirrus_cs35l41.solo=%d" % speaker
            self.assertEqual(header[64:576], expected.ljust(512, b"\0"))
            self.assertEqual(header[:64] + header[576:], original[:64] + original[576:])
            with self.assertRaises(ValueError):
                ramboot.isolate(header, self.marker, speaker)

    def test_isolation_rejects_invalid_profiles_and_truncation(self):
        for speaker in (0, 5, -1):
            with self.assertRaises(ValueError):
                ramboot.isolate(bytearray(4096), self.marker, speaker)
        with self.assertRaises(ValueError):
            ramboot.isolate(bytearray(4096), b"no marker", 1)
        for index in (608, 1631):
            header = bytearray(4096)
            header[index] = 1
            with self.assertRaises(ValueError):
                ramboot.isolate(header, self.marker, 1)
        header = bytearray(4096)
        header[64:574] = b"x" * 510
        with self.assertRaises(ValueError):
            ramboot.isolate(header, self.marker, 1)


class PrologueTest(unittest.TestCase):
    MOV = 0x910003FD
    STORE = 0xF81F83A8
    SUB = 0xD10183FF
    NOP = 0xD503201F

    # .17 selinux_socket_unix_may_send, Image+0x5deef8. STUR x8,[x29,#-8]
    # precedes STRB w10,[sp,#-96]!, leaving the canary below the live SP.
    BUGGY = (0xF800865E, 0xA9BF7BFD, MOV, 0xD000E228, 0xF943C108, 0x5280004A,
             STORE, 0xF9401008, 0xF9401029, 0xF9413D08, 0xF9413D2B, 0x381A0FEA)

    @staticmethod
    def words(*words):
        return struct.pack(f"<{len(words)}I", *words)

    def test_selinux_socket_unix_may_send(self):
        with self.assertRaisesRegex(ValueError, r"1 unsafe ARM64 .*0x8$"):
            row.check_arm64_prologue_safety(self.words(*self.BUGGY))
        # Clang 12 ordering: reserve the frame before spilling the canary.
        clean = self.BUGGY[:3] + (self.SUB,) + self.BUGGY[3:-1] + (0x390003EA,)
        row.check_arm64_prologue_safety(self.words(*clean))

    def test_access_and_allocation_encodings(self):
        # Unscaled stores/loads, signed byte/halfword loads to W or X,
        # LDURSW, STP X and LDP W with negative offsets.
        for access in (0x381FF3A1, 0x785FE3A2, 0xB81FC3A3, 0xF85F83A8,
                       0x389FF3A8, 0x38DFF3A8, 0x789FE3A8, 0x78DFE3A8,
                       0xB89FC3A8, 0xA93F07A0, 0x297F07A0):
            # SUB immediate/shifted, X8, W9 UXTW #4 and pre-indexed stores.
            for alloc in (self.SUB, 0xD14007FF, 0xCB2863FF, 0xCB2953FF,
                          0x381A0FEA, 0x781F0FE1, 0xB81F0FE1, 0xF81F0FE1, 0xA9BF7BFD):
                with self.subTest(access=hex(access), alloc=hex(alloc)):
                    with self.assertRaises(ValueError):
                        row.check_arm64_prologue_safety(self.words(self.MOV, access, alloc))
                    row.check_arm64_prologue_safety(self.words(self.MOV, alloc, access, self.SUB))

    def test_branches_and_near_misses(self):
        for branch in (0x14000001, 0x94000001, 0x54000041, 0xB4000080, 0x35000080,
                       0x36000080, 0xB7000080, 0xD61F0000, 0xD63F0000, 0xD65F03C0):
            for words in ((branch, self.STORE), (self.STORE, branch)):
                row.check_arm64_prologue_safety(self.words(self.MOV, *words, self.SUB))
        # Zero/positive offsets, other bases, indexed pair, post-index and PRFUM.
        for access in (0xF80003A8, 0xF80083A8, 0xF81F83E8, 0xA90007A0,
                       0xA93F07E0, 0xA9BF07A0, 0xF81F87A8, 0xB88003A8,
                       0xB88043A8, 0xB89FC3E8, 0xF89FC3A8):
            row.check_arm64_prologue_safety(self.words(self.MOV, access, self.SUB))
        for alloc in (0xD10003FF, 0xD10183FD, 0x910183FF, 0xF81F07E1, 0xF8008FE1,
                      0xF81F0FA1, 0xF85F0FE1, 0xA93F7BFD, 0xA9C17BFD,
                      0xCB2863FD, 0xCB2863BF):
            row.check_arm64_prologue_safety(self.words(self.MOV, self.STORE, alloc))

    def test_window_alignment_and_truncation(self):
        seq = self.words(self.MOV, *([self.NOP] * 15), self.STORE, self.SUB)
        with self.assertRaises(ValueError):
            row.check_arm64_prologue_safety(seq)
        with self.assertRaises(ValueError):
            row.check_arm64_prologue_safety(self.words(self.MOV, *([self.NOP] * 16),
                                                      self.STORE, self.SUB))
        row.check_arm64_prologue_safety(self.words(self.MOV, *([self.NOP] * 17),
                                                  self.STORE, self.SUB))
        row.check_arm64_prologue_safety(b"x" + seq)
        for cut in range(1, 5):
            row.check_arm64_prologue_safety(seq[:-cut])

    def test_count_once_per_frame_and_report_first_five(self):
        seq = self.words(self.MOV, self.STORE, self.STORE, self.SUB)
        with self.assertRaisesRegex(ValueError, r"189 unsafe .*0x0, 0x10, 0x20, 0x30, 0x40$"):
            row.check_arm64_prologue_safety(seq * 189)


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

    def fixture(self, mode, audio="n", amps="n", extra=b""):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        out = Path(tmp.name)
        boot = out / "arch/arm64/boot"
        boot.mkdir(parents=True)
        data = config(mode, audio, amps) + extra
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
        if amps == "y":
            with (out / "System.map").open("a") as symbols:
                symbols.write("1808 t cs35l41_i2c_driver_init\n"
                              "2004 t __initcall_cs35l41_i2c_driver_init6\n"
                              "1810 T wm_adsp_protection_check\n")
        elif amps == "m":
            modules.extend(sorted(row.AMP_MODULES))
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

    def test_kernel_image_runs_prologue_gate(self):
        out = self.fixture("n")
        boot = out / "arch/arm64/boot"
        image = (boot / "Image").read_bytes()
        image += bytes(-len(image) % 4) + PrologueTest.words(*PrologueTest.BUGGY)
        (boot / "Image").write_bytes(image)
        (boot / "Image.gz").write_bytes(gzip.compress(image))
        with self.assertRaisesRegex(ValueError, "below-SP"):
            row.kernel_image(out, config("n"), RELEASE)

    def test_installed_signatures(self):
        sig = b"CONFIG_MODULE_SIG_ALL=y\n"
        out = self.fixture("m", extra=sig)
        root = out / "modinst/lib/modules" / RELEASE / "kernel"

        def verify():
            row.kernel_image(out, config("m") + sig, RELEASE, "m")

        with self.assertRaisesRegex(ValueError, "Missing installed"):
            verify()
        for item in row.REVANTA_MODULES | {row.WLAN_MODULE}:
            path = root / item
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes((out / item).read_bytes() + b"~Module signature appended~\n")
        verify()
        module = root / row.WLAN_MODULE
        original = module.read_bytes()
        for bad in (original[:-1], original + b"x", original.replace(RELEASE.encode(), b"stale")):
            module.write_bytes(bad)
            with self.assertRaisesRegex(ValueError, "wlan.ko"):
                verify()
        module.write_bytes(original)
        (root / "extra.ko").write_bytes(original)
        with self.assertRaisesRegex(ValueError, "unexpected installed"):
            verify()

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

    def test_amp_profiles(self):
        for mode, count in (("y", 12), ("m", 44)):
            with self.subTest(mode=mode):
                out = self.fixture(mode, mode, mode)
                data = config(mode, mode, mode)
                row.check_revanta_config(data, mode, mode, mode)
                row.kernel_image(out, data, RELEASE, mode, mode, mode)
                self.assertEqual(len((out / "modules.order").read_text().splitlines()), count)
        row.check_revanta_config(config("y", "y") + b"# CONFIG_SND_SOC_CS35L41 is not set\n"
                                 b"CONFIG_SND_SOC_CS35L41_I2C=n\n", "y", "y")

    def test_amp_config_follows_audio(self):
        for mode in ("y", "m"):
            other = "m" if mode == "y" else "y"
            for audio in (other, "n"):
                with self.assertRaisesRegex(ValueError, "Amplifier mode"):
                    row.check_revanta_config(config(mode, audio, mode), mode, audio, mode)
            data = config(mode, mode, mode)
            with self.assertRaisesRegex(ValueError, "CS35L41"):
                row.check_revanta_config(data, mode, mode)
            for key in ("CONFIG_SND_SOC_CS35L41", "CONFIG_SND_SOC_CS35L41_I2C"):
                item = f"{key}={mode}".encode()
                for wrong in (b"", f"{key}={other}".encode(), item + b"\n" + item):
                    with self.assertRaisesRegex(ValueError, key):
                        row.check_revanta_config(data.replace(item, wrong), mode, mode, mode)

    def test_amp_initcall_and_protection(self):
        out = self.fixture("y", "y", "y")
        path = out / "System.map"
        symbols = path.read_bytes()
        for wrong in (symbols.replace(b"driver_init6\n1810", b"driver_init7\n1810"),
                      symbols.replace(b"2004 t", b"202c t"),
                      symbols.replace(b"1808 t", b"1808 d"),
                      symbols + b"2005 t __initcall_cs35l41_i2c_driver_init6\n",
                      symbols.replace(b"protection_check", b"protection_check_stub"),
                      symbols.replace(b"1810 T", b"1810 D")):
            path.write_bytes(wrong)
            with self.assertRaisesRegex(ValueError, "initcall|protection"):
                row.kernel_image(out, config("y", "y", "y"), RELEASE, "y", "y", "y")
        path.write_bytes(symbols)
        module = out / "sound/soc/codecs/cs35l41/cirrus_cs35l41.ko"
        module.parent.mkdir(parents=True)
        module.touch()
        with self.assertRaisesRegex(ValueError, "Stale Cirrus"):
            row.kernel_image(out, config("y", "y", "y"), RELEASE, "y", "y", "y")

    def test_amp_module_identity_and_list(self):
        out = self.fixture("m", "m", "m")
        data = config("m", "m", "m")
        order = out / "modules.order"
        entries = order.read_text()
        for module in ("cirrus_cs35l41", "cirrus_wm_adsp"):
            name = f"sound/soc/codecs/cs35l41/{module}.ko"
            path = out / name
            payload = path.read_bytes()
            path.write_bytes(payload.replace(b"name=" + module.encode(), b"name=other"))
            with self.assertRaisesRegex(ValueError, "module name"):
                row.kernel_image(out, data, RELEASE, "m", "m", "m")
            path.write_bytes(payload)
            order.write_text(entries.replace(f"kernel/{name}\n", ""))
            with self.assertRaisesRegex(ValueError, "Missing modules"):
                row.kernel_image(out, data, RELEASE, "m", "m", "m")
            order.write_text(entries)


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


class LtoInitcallTest(unittest.TestCase):
    def test_distinct_level_and_counter(self):
        symbols = (b"ff10 t hdd_module_init.cfi.llvm.12345\n"
                   b"ff50 d __initcall_91_775_hdd_module_init7.llvm.444\n")
        self.assertEqual(0xff50, row.initcall_address(symbols, 'hdd_module_init', 7, 'WLAN'))
        hashed = symbols.replace(b".cfi.llvm.12345", b"$" + b"b" * 32)
        self.assertEqual(0xff50, row.initcall_address(hashed, "hdd_module_init", 7, "WLAN"))
        for invalid in (symbols + symbols, hashed.replace(b"$b", b"$"),
                        symbols.replace(b'91_775', b'opaque'),
                        symbols.replace(b'init7.', b'init6.'),
                        symbols.replace(b'init.cfi', b'init_alias.cfi'),
                        symbols.replace(b'.llvm.444', b'.llvm.other')):
            with self.assertRaises(ValueError):
                row.initcall_address(invalid, 'hdd_module_init', 7, 'WLAN')
