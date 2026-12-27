# SPDX-License-Identifier: GPL-2.0-only
"""Offline FCM comparator tests with a minimal synthetic matrix."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
from io import StringIO
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

if __package__:
    from . import matrix
else:
    import matrix


COMMON = """# CONFIG_ANDROID_LOW_MEMORY_KILLER is not set
CONFIG_CC_IS_CLANG=y
CONFIG_ANDROID_BINDER_DEVICES="binder,hwbinder,vndbinder"
"""
XML = """<kernel minlts="4.14.336" />
<group>
  <conditions>
    <config><key>CONFIG_ARM64</key><value type="bool">y</value></config>
  </conditions>
  <config><key>CONFIG_KFENCE</key><value type="bool">y</value></config>
</group>
<group>
  <conditions>
    <config><key>CONFIG_HAVE_ARCH_VMAP_STACK</key><value type="bool">y</value></config>
    <config><key>CONFIG_KASAN_SW_TAGS</key><value type="bool">n</value></config>
  </conditions>
  <config><key>CONFIG_VMAP_STACK</key><value type="bool">y</value></config>
</group>
"""
RELEASE = "4.14.357.revanta.2026.12.14"
CONFIG = """# Linux/arm64 4.14.357 Kernel Configuration
CONFIG_ARM64=y
CONFIG_CC_IS_CLANG=y
CONFIG_ANDROID_BINDER_DEVICES="binder,hwbinder,vndbinder"
CONFIG_KFENCE=y
"""


class MatrixTest(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.release = self.root / "include/config/kernel.release"
        self.release.parent.mkdir(parents=True)
        digests = {}
        for name, data in ((matrix.BASE, COMMON), (matrix.CONDITIONS, XML)):
            (self.root / name).write_text(data)
            digests[name] = hashlib.sha256(data.encode()).hexdigest()
        hashes = patch.dict(matrix.SHA256, digests)
        hashes.start()
        self.addCleanup(hashes.stop)

    def check(self, expected, config=CONFIG, release=RELEASE):
        path = self.root / ".config"
        path.write_text(config)
        argv = [str(self.root), str(path)]
        if release is not None:
            argv.extend(["--release", release])
        output = StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            code = matrix.main(argv)
        self.assertEqual(code, expected, output.getvalue())
        return output.getvalue()

    def test_common_and_arm64(self):
        self.assertIn("common 3 diff 0", self.check(0))
        self.assertIn("conditional 1 diff 0", self.check(0))
        self.check(0, CONFIG + "# CONFIG_ANDROID_LOW_MEMORY_KILLER is not set\n")
        self.check(1, CONFIG + "CONFIG_ANDROID_LOW_MEMORY_KILLER=y\n")
        self.check(1, CONFIG.replace("binder,hwbinder,vndbinder", "binder"))
        self.check(1, CONFIG.replace("CONFIG_CC_IS_CLANG=y", ""))
        self.check(1, CONFIG.replace("CONFIG_KFENCE=y", "CONFIG_KFENCE=m"))
        self.check(2, CONFIG.replace("CONFIG_ARM64=y", ""))

    def test_condition_recomputed_for_each_config(self):
        config = CONFIG + "CONFIG_HAVE_ARCH_VMAP_STACK=y\n"
        self.assertIn("conditional 2 diff 1", self.check(1, config))
        self.assertIn("CONFIG_VMAP_STACK n -> y",
                      self.check(1, config + "# CONFIG_VMAP_STACK is not set\n"))
        self.check(0, config + "CONFIG_VMAP_STACK=y\n")
        self.assertIn("conditional 1 diff 0", self.check(0, config + "CONFIG_KASAN_SW_TAGS=y\n"))

    def test_reference_digests(self):
        for name in (matrix.BASE, matrix.CONDITIONS):
            path = self.root / name
            original = path.read_bytes()
            path.write_bytes(original + b"\n")
            self.assertIn("SHA-256", self.check(2))
            path.unlink()
            self.check(2)
            path.write_bytes(original)

    def test_release_provenance(self):
        self.check(2, release=None)
        self.release.write_text(RELEASE + "\n")
        self.check(0, release=None)
        self.check(0)
        self.check(2, release=RELEASE + "0")
        self.check(2, CONFIG.replace("arm64", "x86"))
        self.check(2, CONFIG.replace("4.14.357", "4.14.356"))

    def test_lts_floor_and_family(self):
        bare = CONFIG.split("\n", 1)[1]
        self.check(0, bare, "4.14.336")
        self.check(0, CONFIG, "4.14.357+")
        for bad in ["4.14.335", "4.9.900", "4.15.336", "4.14", "4.14.336foo", ""]:
            self.check(2, bare, bad)

    def test_invalid_config(self):
        for extra in ("CONFIG_KFENCE=y", "# CONFIG_KFENCE is not set",
                      "CONFIG_BAD=", "CONFIG_=y", "CONFIG_BAD=y extra", "not_an_assignment"):
            self.check(2, CONFIG + extra)
