# SPDX-License-Identifier: GPL-2.0-only
"""Host-only synthetic checks for final vendor module verification."""
import hashlib
import json
from pathlib import Path
import shutil
import struct
from tempfile import TemporaryDirectory
import unittest

if __package__:
    from . import module_order, module_signatures, phase4, row, vendor_modules
else:
    import module_order
    import module_signatures
    import phase4
    import row
    import vendor_modules


RELEASE = phase4.VERSION + "-revanta.2026.12.25"
MODULES = sorted(phase4.MODULES)
AUDIO = list(module_order.AUTOLOAD_ORDER)
DEPS = {
    module_order.AMP_ORDER[1]: [module_order.AMP_ORDER[0]],
    "techpack/audio/q6_notifier_dlkm.ko": [
        "techpack/audio/q6_pdr_dlkm.ko",
    ],
    "techpack/audio/apr_dlkm.ko": [
        "techpack/audio/q6_pdr_dlkm.ko",
        "techpack/audio/q6_notifier_dlkm.ko",
        "techpack/audio/snd_event_dlkm.ko",
    ],
    "techpack/audio/adsp_loader_dlkm.ko": ["techpack/audio/apr_dlkm.ko"],
    "techpack/audio/q6_dlkm.ko": ["techpack/audio/adsp_loader_dlkm.ko"],
    "techpack/audio/platform_dlkm.ko": ["techpack/audio/apr_dlkm.ko"],
    "techpack/audio/machine_dlkm.ko": [
        "techpack/audio/q6_dlkm.ko",
        "techpack/audio/platform_dlkm.ko",
        module_order.AMP_ORDER[1],
    ],
}


def signed_module(path):
    content = b"J706F-FIXTURE:" + path.encode("ascii")
    signature = b"signature:" + path.encode("ascii")
    info = struct.pack(">8BI", 0, 0, 2, 0, 0, 0, 0, 0, len(signature))
    return content + signature + info + module_signatures.MODULE_SIGNATURE


def closure(path):
    result = set()
    pending = list(DEPS.get(path, ()))
    while pending:
        item = pending.pop()
        if item not in result:
            result.add(item)
            pending.extend(DEPS.get(item, ()))
    return result


def resolved(path):
    order = []

    def visit(item):
        for dep in sorted(DEPS.get(item, ())):
            visit(dep)
        if item not in order:
            order.append(item)

    visit(path)
    return order


class VendorModulesTest(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.bundle = self.root / "bundle"
        self.vendor = self.root / "vendor"
        self.write_fixture()

    def write_fixture(self, modules=None):
        for root in (self.bundle, self.vendor):
            if root.exists():
                shutil.rmtree(root)
        modules = {path: signed_module(path) for path in MODULES} \
            if modules is None else modules
        hashes = {
            path: hashlib.sha256(data).hexdigest()
            for path, data in modules.items()
        }
        bundle_mods = self.bundle / "vendor/lib/modules"
        vendor_mods = self.vendor / "lib/modules"
        bundle_mods.mkdir(parents=True, exist_ok=True)
        vendor_mods.mkdir(parents=True, exist_ok=True)
        for path in MODULES:
            name = Path(path).name
            (bundle_mods / name).write_bytes(modules[path])
            (vendor_mods / name).write_bytes(modules[path])
        dep_lines = []
        for path in MODULES:
            deps = [Path(item).name for item in reversed(resolved(path)[:-1])]
            line = f"/vendor/lib/modules/{Path(path).name}:"
            if deps:
                line += " " + " ".join(
                    f"/vendor/lib/modules/{name}" for name in deps)
            dep_lines.append(line)
        files = {
            "modules.load": "".join(
                Path(path).stem + "\n" for path in AUDIO),
            "modules.dep": "\n".join(dep_lines) + "\n",
            "modules.alias": "# fixture alias\n",
            "modules.softdep": "# fixture softdep\n",
        }
        for name, text in files.items():
            (bundle_mods / name).write_text(text)
            (vendor_mods / name).write_text(text)
        report = {
            "release": RELEASE,
            "profile": "row",
            "wifi": row.WLAN_MODULE,
            "signatures": {
                "release": RELEASE,
                "cert_sha256": "0" * 64,
                "signer_cert_sha256": "0" * 64,
                "modules": hashes,
            },
            "modules": {
                path: {
                    "imports": 0,
                    "resolved": resolved(path),
                    "sha256": hashes[path],
                }
                for path in MODULES
            },
            "dependencies": {
                path: sorted(DEPS.get(path, ())) for path in MODULES
            },
            "autoload": AUDIO,
            "image_sha256": "0" * 64,
        }
        (self.bundle / "modules.json").write_text(
            json.dumps(report, sort_keys=True) + "\n")
        order = AUDIO + sorted(set(MODULES) - set(AUDIO))
        (self.bundle / "load-order.txt").write_text("\n".join(order) + "\n")
        self.report = report
        return report

    def rewrite_both(self, name, text):
        (self.bundle / "vendor/lib/modules" / name).write_text(text)
        (self.vendor / "lib/modules" / name).write_text(text)

    def rewrite_report(self, report):
        self.report = report
        (self.bundle / "modules.json").write_text(
            json.dumps(report, sort_keys=True) + "\n")

    def test_success_returns_counts_order_and_no_paths(self):
        result = vendor_modules.verify(self.bundle, self.vendor)
        self.assertEqual(result["release"], RELEASE)
        self.assertEqual(result["module_count"], len(MODULES))
        self.assertEqual(result["signature_trailer_count"], len(MODULES))
        self.assertNotIn("signed_count", result)
        self.assertEqual(result["sha256_count"], len(MODULES))
        self.assertEqual(result["metadata_count"], 4)
        self.assertEqual(result["autoload_count"], len(AUDIO))
        self.assertFalse(result["wlan_autoload"])
        self.assertEqual(result["autoload"], AUDIO)
        self.assertEqual(len(result["order"]), len(MODULES))
        self.assertEqual(set(result["order"]), set(MODULES))
        self.assertNotIn(row.WLAN_MODULE, result["autoload"])
        rendered = json.dumps(result)
        self.assertNotIn(str(self.root), rendered)
        self.assertEqual(json.loads(rendered), result)

    def test_bundle_notices_stay_out_of_vendor(self):
        expected = vendor_modules.verify(self.bundle, self.vendor)
        for name in ("COPYING", "NOTICE"):
            (self.bundle / name).write_text(name)
        self.assertEqual(vendor_modules.verify(self.bundle, self.vendor), expected)

    def test_lineage_modules_dep_order_and_relative_paths_accepted(self):
        lines = []
        for path in reversed(MODULES):
            deps = [Path(item).name for item in reversed(resolved(path)[:-1])]
            line = f"lib/modules/{Path(path).name}:"
            if deps:
                line += " " + " ".join(
                    f"vendor/lib/modules/{name}" for name in deps)
            lines.append(line)
        metadata = "\n".join(lines) + "\n"
        self.rewrite_both("modules.dep", metadata)
        result = vendor_modules.verify(self.bundle, self.vendor)
        self.assertEqual(result["module_count"], len(MODULES))

    def test_prerequisite_must_load_before_its_consumer(self):
        lines = (self.vendor / "lib/modules/modules.dep").read_text().splitlines()
        for i, line in enumerate(lines):
            if "/adsp_loader_dlkm.ko:" in line:
                owner, deps = line.split(":")
                lines[i] = owner + ": " + " ".join(reversed(deps.split()))
        self.rewrite_both("modules.dep", "\n".join(lines) + "\n")
        with self.assertRaisesRegex(ValueError, "Late prerequisite"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_android_alias_warnings(self):
        self.rewrite_both("modules.alias", "alias i2c:tabla top level wcd_core_dlkm\n")
        result = vendor_modules.verify(self.bundle, self.vendor)
        self.assertEqual(result["android_ignored_aliases"], ["i2c:tabla top level wcd_core_dlkm"])
        for line in ("alias invalid name wlan", "alias invalid unknown", "invalid"):
            self.rewrite_both("modules.alias", line + "\n")
            with self.assertRaisesRegex(ValueError, "alias"):
                vendor_modules.verify(self.bundle, self.vendor)

    def test_modules_dep_requires_full_transitive_closure(self):
        original = (self.bundle / "vendor/lib/modules/modules.dep").read_text()
        shortened = original.replace(
            " /vendor/lib/modules/q6_notifier_dlkm.ko", "", 1)
        self.rewrite_both("modules.dep", shortened)
        with self.assertRaisesRegex(ValueError, "Missing dependency edge"):
            vendor_modules.verify(self.bundle, self.vendor)
        extra = sorted(row.REVANTA_MODULES)[0]
        stale = original.replace(
            f"/vendor/lib/modules/{Path(row.WLAN_MODULE).name}:",
            f"/vendor/lib/modules/{Path(row.WLAN_MODULE).name}: "
            f"/vendor/lib/modules/{Path(extra).name}",
        )
        self.rewrite_both("modules.dep", stale)
        with self.assertRaisesRegex(ValueError, "Stale dependency edge"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_vendor_module_tamper_and_missing(self):
        name = Path(MODULES[0]).name
        path = self.vendor / "lib/modules" / name
        data = bytearray(path.read_bytes())
        data[0] ^= 1
        path.write_bytes(bytes(data))
        with self.assertRaisesRegex(ValueError, "differs"):
            vendor_modules.verify(self.bundle, self.vendor)
        self.write_fixture()
        path.unlink()
        with self.assertRaisesRegex(ValueError, "Unexpected vendor .ko set"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_extra_module_paths(self):
        for relative in ("lib/modules/extra.ko", "lib/modules/sub/extra.ko", "etc/extra.ko"):
            with self.subTest(path=relative):
                self.write_fixture()
                path = self.vendor / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(signed_module("x"))
                with self.assertRaisesRegex(ValueError, "Unexpected vendor .ko set") as ctx:
                    vendor_modules.verify(self.bundle, self.vendor)
                self.assertIn(relative, str(ctx.exception))

    def test_metadata_must_be_identical_regular_and_within_roots(self):
        (self.vendor / "lib/modules/modules.alias").write_text("changed\n")
        with self.assertRaisesRegex(ValueError, "modules.alias differs"):
            vendor_modules.verify(self.bundle, self.vendor)
        self.write_fixture()
        (self.vendor / "lib/modules/modules.softdep").unlink()
        with self.assertRaisesRegex(ValueError, "Missing vendor modules.softdep"):
            vendor_modules.verify(self.bundle, self.vendor)
        self.write_fixture()
        target = self.root / "outside"
        target.write_text("outside\n")
        (self.vendor / "lib/modules/modules.load").unlink()
        (self.vendor / "lib/modules/modules.load").symlink_to(target)
        with self.assertRaisesRegex(ValueError, "Linked|Symlink|Missing"):
            vendor_modules.verify(self.bundle, self.vendor)
        self.write_fixture()
        outside = self.root / "outside-modules"
        outside.mkdir()
        for entry in (self.vendor / "lib/modules").iterdir():
            entry.rename(outside / entry.name)
        (self.vendor / "lib/modules").rmdir()
        (self.vendor / "lib/modules").symlink_to(outside)
        with self.assertRaisesRegex(ValueError, "Missing or linked"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_unsigned_module_rejected_even_with_matching_hashes(self):
        name = Path(MODULES[0]).name
        bundle_path = self.bundle / "vendor/lib/modules" / name
        vendor_path = self.vendor / "lib/modules" / name
        unsigned = b"unsigned fixture"
        bundle_path.write_bytes(unsigned)
        vendor_path.write_bytes(unsigned)
        report = json.loads(json.dumps(self.report))
        digest = hashlib.sha256(unsigned).hexdigest()
        report["modules"][MODULES[0]]["sha256"] = digest
        report["signatures"]["modules"][MODULES[0]] = digest
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "signature"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_modules_json_set_hash_deps_and_autoload_contracts(self):
        report = json.loads(json.dumps(self.report))
        del report["modules"][MODULES[0]]
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "module set"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["modules"][MODULES[0]]["sha256"] = "f" * 64
        report["signatures"]["modules"][MODULES[0]] = "f" * 64
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["signatures"]["modules"][MODULES[0]] = "f" * 64
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "Signature digest mismatch"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["dependencies"][MODULES[0]] = ["drivers/absent.ko"]
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "Unknown dependency"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["autoload"][0], report["autoload"][1] = (
            report["autoload"][1], report["autoload"][0])
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "audio autoload order"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["autoload"][0] = row.WLAN_MODULE
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "autoload"):
            vendor_modules.verify(self.bundle, self.vendor)

        self.write_fixture()
        report = json.loads(json.dumps(self.report))
        report["profile"] = "zui12"
        self.rewrite_report(report)
        with self.assertRaisesRegex(ValueError, "ROW bundle"):
            vendor_modules.verify(self.bundle, self.vendor)

    def test_bundle_extra_ko_and_symlink_module_rejected(self):
        extra = self.bundle / "extra.ko"
        extra.write_bytes(signed_module("x"))
        with self.assertRaisesRegex(ValueError, "Unexpected bundle .ko set"):
            vendor_modules.verify(self.bundle, self.vendor)
        self.write_fixture()
        name = Path(MODULES[0]).name
        target = self.root / "outside.ko"
        target.write_bytes(signed_module(MODULES[0]))
        path = self.bundle / "vendor/lib/modules" / name
        path.unlink()
        path.symlink_to(target)
        with self.assertRaisesRegex(ValueError, "Symlink"):
            vendor_modules.verify(self.bundle, self.vendor)


if __name__ == "__main__":
    unittest.main()
