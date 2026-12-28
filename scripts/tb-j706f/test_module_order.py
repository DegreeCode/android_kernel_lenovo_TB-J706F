# SPDX-License-Identifier: GPL-2.0-only
"""Synthetic fixtures for installed module dependency and order checks."""
from __future__ import annotations

import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

if __package__:
    from . import module_order, row
else:
    import module_order
    import row


RELEASE = "4.14.357.revanta.2026.12.4"
ALL = sorted(
    row.REVANTA_MODULES | {row.WLAN_MODULE}
    | row.AUDIO_MODULES | row.AMP_MODULES
)
RDBG = "drivers/char/rdbg.ko"
MMC = "drivers/mmc/core/mmc_test.ko"
LCD = "drivers/video/backlight/lcd.ko"
BR = "net/bridge/br_netfilter.ko"

DEFAULT_DEPS = {
    module_order.AMP_ORDER[1]: [module_order.AMP_ORDER[0]],
    "techpack/audio/q6_notifier_dlkm.ko": ["techpack/audio/q6_pdr_dlkm.ko"],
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


def metadata_name(path):
    if path == module_order.AMP_ORDER[0]:
        return "cirrus-wm-adsp"
    if path == "techpack/audio/platform_dlkm.ko":
        return "platform-dlkm"
    return Path(path).stem.replace("-", "_")


def modinfo(path, depends=(), softdeps=()):
    entries = [
        f"vermagic={RELEASE} SMP",
        f"name={Path(path).stem.replace('-', '_')}",
        "depends=" + ",".join(depends),
    ]
    entries.extend(f"softdep={value}" for value in softdeps)
    return b"\0".join(entry.encode("ascii") for entry in entries) + b"\0"


def write_fixture(out, deps=None, softdeps=None):
    deps = DEFAULT_DEPS if deps is None else deps
    softdeps = {} if softdeps is None else softdeps
    base = out / "modinst" / "lib" / "modules" / RELEASE
    root = base / "kernel"
    for path in ALL:
        module = root / path
        module.parent.mkdir(parents=True, exist_ok=True)
        names = [metadata_name(dep) for dep in deps.get(path, [])]
        module.write_bytes(modinfo(path, names, softdeps.get(path, ())))
    lines = []
    for path in ALL:
        closure = set(deps.get(path, []))
        for _ in range(len(deps)):
            closure.update(d for node in tuple(closure) for d in deps.get(node, []))
        listed = " ".join(f"kernel/{dep}" for dep in sorted(closure))
        lines.append(f"kernel/{path}: {listed}".rstrip())
    (base / "modules.dep").write_text("\n".join(lines) + "\n")
    (base / "modules.alias").write_text("# test\n")
    (base / "modules.softdep").write_text("".join(
        f"softdep {Path(k).stem.replace('-', '_')} {rule}\n"
        for k in ALL for rule in softdeps.get(k, [])))
    return root, base


def rewrite_depends(root, path, depends, softdeps=()):
    names = [metadata_name(dep) for dep in depends]
    (root / path).write_bytes(modinfo(path, names, softdeps))


class ModuleOrderTest(unittest.TestCase):
    def setUp(self):
        sections = patch.object(module_order, "_modinfo_section", Path.read_bytes)
        sections.start()
        self.addCleanup(sections.stop)
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.out = Path(temp.name)

    def test_default_order_autoload_dependencies_and_no_writes(self):
        root, _ = write_fixture(self.out)
        before = {
            path.relative_to(self.out).as_posix(): path.read_bytes()
            for path in self.out.rglob("*") if path.is_file()
        }
        result = module_order.verify_order(self.out, RELEASE, ALL)
        after = {
            path.relative_to(self.out).as_posix(): path.read_bytes()
            for path in self.out.rglob("*") if path.is_file()
        }
        self.assertEqual(before, after)
        self.assertEqual(json.loads(json.dumps(result)), result)
        self.assertEqual(len(result["order"]), 44)
        self.assertEqual(set(result["order"]), set(ALL))
        self.assertEqual(len(result["autoload"]), 32)
        self.assertEqual(result["autoload"], list(module_order.AUTOLOAD_ORDER))
        self.assertEqual(result["order"][-1], row.WLAN_MODULE)
        self.assertEqual(set(result["dependencies"]), set(ALL))
        self.assertEqual(
            result["dependencies"][module_order.AMP_ORDER[1]],
            [module_order.AMP_ORDER[0]],
        )
        self.assertEqual(
            result["dependencies"]["techpack/audio/machine_dlkm.ko"],
            sorted(DEFAULT_DEPS["techpack/audio/machine_dlkm.ko"]),
        )
        self.assertEqual(
            result["dependencies"]["techpack/audio/q6_notifier_dlkm.ko"],
            ["techpack/audio/q6_pdr_dlkm.ko"],
        )
        positions = {path: index for index, path in enumerate(result["order"])}
        for module, deps in result["dependencies"].items():
            for dep in deps:
                self.assertLess(positions[dep], positions[module])
        self.assertTrue(all(
            not result["dependencies"][path] for path in row.REVANTA_MODULES
        ))
        # A kernel/ prefix on passed paths resolves to the same kernel paths.
        prefixed = ["kernel/" + path for path in ALL]
        self.assertEqual(
            module_order.verify_order(self.out, RELEASE, prefixed), result
        )
        self.assertTrue(root.is_dir())

    def test_missing_duplicate_and_unexpected_modules(self):
        root, _ = write_fixture(self.out)
        with self.assertRaisesRegex(ValueError, "Missing modules"):
            module_order.verify_order(self.out, RELEASE, ALL[1:])
        with self.assertRaisesRegex(ValueError, "Duplicate module"):
            module_order.verify_order(self.out, RELEASE, ALL + [ALL[0]])
        with self.assertRaisesRegex(ValueError, "Duplicate module"):
            module_order.verify_order(
                self.out, RELEASE, ALL + ["kernel/" + ALL[0]]
            )
        with self.assertRaisesRegex(ValueError, "unexpected modules"):
            module_order.verify_order(
                self.out, RELEASE, ALL[:-1] + ["drivers/extra.ko"]
            )
        (root / ALL[0]).unlink()
        with self.assertRaisesRegex(ValueError, "Missing installed modules"):
            module_order.verify_order(self.out, RELEASE, ALL)
        write_fixture(self.out)
        extra = root / "drivers/extra.ko"
        extra.write_bytes(modinfo("drivers/extra.ko"))
        with self.assertRaisesRegex(ValueError, "unexpected installed modules"):
            module_order.verify_order(self.out, RELEASE, ALL)

    def test_modules_dep_mismatch_and_stale_edges(self):
        root, base = write_fixture(self.out)
        dep_file = base / "modules.dep"
        original = dep_file.read_text()

        lines = original.splitlines()
        missing_line = next(line for line in lines if "q6_notifier_dlkm.ko:" in line)
        dep_file.write_text("\n".join(
            line for line in lines if line != missing_line
        ) + "\n")
        with self.assertRaisesRegex(ValueError, "Missing modules.dep"):
            module_order.verify_order(self.out, RELEASE, ALL)

        dep_file.write_text(original + "kernel/drivers/extra.ko:\n")
        with self.assertRaisesRegex(ValueError, "stale modules.dep"):
            module_order.verify_order(self.out, RELEASE, ALL)

        dep_file.write_text(original + missing_line + "\n")
        with self.assertRaisesRegex(ValueError, "Duplicate modules.dep"):
            module_order.verify_order(self.out, RELEASE, ALL)

        stale = original.replace(
            f"kernel/{row.WLAN_MODULE}:",
            f"kernel/{row.WLAN_MODULE}: kernel/{RDBG}",
        )
        dep_file.write_text(stale)
        with self.assertRaisesRegex(ValueError, "Stale dependency edge"):
            module_order.verify_order(self.out, RELEASE, ALL)

        missing_edge = original.replace(
            f"kernel/techpack/audio/q6_notifier_dlkm.ko: "
            f"kernel/techpack/audio/q6_pdr_dlkm.ko",
            "kernel/techpack/audio/q6_notifier_dlkm.ko:",
        )
        dep_file.write_text(missing_edge)
        with self.assertRaisesRegex(ValueError, "Missing dependency edge"):
            module_order.verify_order(self.out, RELEASE, ALL)

        duplicate = original.replace(
            f"kernel/{row.WLAN_MODULE}:",
            f"kernel/{row.WLAN_MODULE}: kernel/{RDBG} kernel/{RDBG}",
        )
        dep_file.write_text(duplicate)
        with self.assertRaisesRegex(ValueError, "Duplicate modules.dep"):
            module_order.verify_order(self.out, RELEASE, ALL)

        write_fixture(self.out)
        rewrite_depends(root, "techpack/audio/q6_notifier_dlkm.ko", [])
        with self.assertRaisesRegex(ValueError, "Stale dependency edge"):
            module_order.verify_order(self.out, RELEASE, ALL)

        write_fixture(self.out)
        rewrite_depends(
            root,
            "techpack/audio/q6_notifier_dlkm.ko",
            ["techpack/audio/q6_pdr_dlkm.ko", "absent_dlkm"],
        )
        with self.assertRaisesRegex(ValueError, "Missing dependency module"):
            module_order.verify_order(self.out, RELEASE, ALL)

        write_fixture(self.out)
        dep_file.write_text(original)
        dep_file.unlink()
        with self.assertRaisesRegex(ValueError, "Missing modules.dep"):
            module_order.verify_order(self.out, RELEASE, ALL)

    def test_cycles_are_rejected_for_hard_and_softdependencies(self):
        deps = {path: list(values) for path, values in DEFAULT_DEPS.items()}
        deps[LCD] = [BR]
        deps[BR] = [LCD]
        write_fixture(self.out, deps=deps)
        with self.assertRaisesRegex(ValueError, "Dependency cycle"):
            module_order.verify_order(self.out, RELEASE, ALL)

        with TemporaryDirectory() as temp:
            out = Path(temp)
            write_fixture(out, softdeps={MMC: ["pre: lcd"], LCD: ["pre: mmc_test"]})
            with self.assertRaisesRegex(ValueError, "Dependency cycle"):
                module_order.verify_order(out, RELEASE, ALL)

        with TemporaryDirectory() as temp:
            out = Path(temp)
            deps = {path: list(values) for path, values in DEFAULT_DEPS.items()}
            deps[MMC] = [MMC]
            write_fixture(out, deps=deps)
            with self.assertRaisesRegex(ValueError, "Dependency cycle"):
                module_order.verify_order(out, RELEASE, ALL)

    def test_softdeps_order_modules_and_ignore_missing_targets(self):
        softdeps = {MMC: ["pre: lcd absent_module post: rdbg"]}
        write_fixture(self.out, softdeps=softdeps)
        result = module_order.verify_order(self.out, RELEASE, ALL)
        positions = {path: index for index, path in enumerate(result["order"])}
        self.assertLess(positions[LCD], positions[MMC])
        self.assertLess(positions[MMC], positions[RDBG])
        self.assertEqual(result["dependencies"][MMC], [])
        self.assertEqual(result["order"][-1], row.WLAN_MODULE)
        self.assertEqual(len(result["autoload"]), 32)
        self.assertNotIn(row.WLAN_MODULE, result["autoload"])

        with TemporaryDirectory() as temp:
            out = Path(temp)
            _, base = write_fixture(out, softdeps={
                RDBG: ["pre: lcd post: br_netfilter", "pre: absent_module"]
            })
            result = module_order.verify_order(out, RELEASE, ALL)
            positions = {path: index for index, path in enumerate(result["order"])}
            self.assertLess(positions[LCD], positions[RDBG])
            self.assertLess(positions[RDBG], positions[BR])

    def test_alias_and_softdep_indexes(self):
        root, base = write_fixture(self.out)
        path = root / LCD
        path.write_bytes(path.read_bytes() + b"alias=i2c:two words\0")
        with self.assertRaisesRegex(ValueError, "Stale modules.alias"):
            module_order.verify_order(self.out, RELEASE, ALL)
        (base / "modules.alias").write_text("alias i2c:two words lcd\n")
        module_order.verify_order(self.out, RELEASE, ALL)
        (base / "modules.softdep").write_text("softdep lcd pre: mmc_test\n")
        with self.assertRaisesRegex(ValueError, "Stale modules.softdep"):
            module_order.verify_order(self.out, RELEASE, ALL)
        (base / "modules.softdep").unlink()
        with self.assertRaisesRegex(ValueError, "Missing or linked"):
            module_order.verify_order(self.out, RELEASE, ALL)

    def test_bad_paths_release_and_module_metadata(self):
        write_fixture(self.out)
        with self.assertRaisesRegex(ValueError, "Invalid module path"):
            module_order.verify_order(
                self.out, RELEASE, ALL[:-1] + ["../escape.ko"]
            )
        with self.assertRaisesRegex(ValueError, "Invalid module path"):
            module_order.verify_order(
                self.out, RELEASE, ALL[:-1] + ["drivers/not_a_module"]
            )
        with self.assertRaisesRegex(ValueError, "Invalid module release"):
            module_order.verify_order(self.out, "../release", ALL)
        with self.assertRaisesRegex(ValueError, "must not be a string"):
            module_order.verify_order(self.out, RELEASE, "x" * 44)
        root, _ = write_fixture(self.out)
        target = root / "techpack/audio/q6_pdr_dlkm.ko"
        target.write_bytes(
            target.read_bytes()
            + b"\0name=other_module\0"
        )
        with self.assertRaisesRegex(ValueError, "Duplicate modinfo name"):
            module_order.verify_order(self.out, RELEASE, ALL)
        target.write_bytes(
            b"\0depends=\0depends=\0"
        )
        with self.assertRaisesRegex(ValueError, "Duplicate modinfo depends"):
            module_order.verify_order(self.out, RELEASE, ALL)


if __name__ == "__main__":
    unittest.main()
