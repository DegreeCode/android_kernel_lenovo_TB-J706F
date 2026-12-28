# SPDX-License-Identifier: GPL-2.0-only
"""Verify final vendor modules against a trusted Phase 4 ROW bundle."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import stat

if __package__:
    from . import module_order, module_signatures, phase4, row
else:
    import module_order
    import module_signatures
    import phase4
    import row


MODULES = phase4.MODULES
MODULE_BY_NAME = {Path(path).name: path for path in MODULES}
METADATA = ("modules.load", "modules.dep", "modules.alias", "modules.softdep")
RELEASE_RE = re.compile(
    r"4\.14\.357[.-]revanta\.\d{4}\.\d{1,2}\.\d{1,9}(?:-zui12)?"
)
require = phase4.require


def _safe_dir(root, parts, label):
    current = Path(root)
    require(not current.is_symlink() and current.is_dir(), f"Missing {label} root")
    for part in parts:
        current = current / part
        require(not current.is_symlink() and current.is_dir(),
                f"Missing or linked {label} directory: {part}")
    return current


def _regular(path, label):
    try:
        mode = path.lstat().st_mode
    except OSError as exc:
        raise ValueError(f"Missing {label}") from exc
    require(not stat.S_ISLNK(mode), f"Symlink in {label}")
    require(stat.S_ISREG(mode), f"Non-regular {label}")


def _find_modules(root, label):
    found = set()
    stack = [(Path(root), "")]
    while stack:
        directory, relative = stack.pop()
        try:
            with os.scandir(directory) as entries:
                items = list(entries)
        except OSError as exc:
            raise ValueError(f"Unable to inspect {label}") from exc
        for entry in items:
            relpath = f"{relative}/{entry.name}" if relative else entry.name
            try:
                mode = entry.stat(follow_symlinks=False).st_mode
            except OSError as exc:
                raise ValueError(f"Unable to inspect {label}") from exc
            if entry.name.endswith(".ko"):
                require(not stat.S_ISLNK(mode),
                        f"Symlink module in {label}: {relpath}")
                require(stat.S_ISREG(mode),
                        f"Non-regular module in {label}: {relpath}")
                found.add(relpath)
            elif stat.S_ISLNK(mode):
                continue
            if stat.S_ISDIR(mode):
                stack.append((Path(entry.path), relpath))
    return found


def _dep_module(raw, label):
    require(isinstance(raw, str) and raw and "\0" not in raw
            and "\\" not in raw, f"Invalid {label} module path")
    text = raw
    for prefix in ("/vendor/lib/modules/", "vendor/lib/modules/",
                   "/lib/modules/", "lib/modules/"):
        if text.startswith(prefix):
            text = text[len(prefix):]
            break
    require(text and "/" not in text and text not in (".", "..")
            and text.endswith(".ko") and text in MODULE_BY_NAME,
            f"Unexpected module in {label}: {raw}")
    return MODULE_BY_NAME[text]


def _read_dep(text, closures):
    mapping = {}
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        require(":" in line, f"Malformed modules.dep line {number}")
        left, right = line.split(":", 1)
        module = _dep_module(left.strip(), "modules.dep")
        require(module not in mapping,
                f"Duplicate modules.dep entry for {module}")
        deps = []
        seen = set()
        for token in right.split():
            dep = _dep_module(token, "modules.dep")
            require(dep not in seen, f"Duplicate modules.dep dependency {dep}")
            seen.add(dep)
            deps.append(dep)
        mapping[module] = deps
    missing = sorted(MODULES - set(mapping))
    extra = sorted(set(mapping) - MODULES)
    require(not missing and not extra,
            f"Unexpected modules.dep entries: missing {missing}, extra {extra}")
    for module in sorted(MODULES):
        listed = set(mapping[module])
        expected = closures[module]
        stale = sorted(listed - expected)
        absent = sorted(expected - listed)
        require(not stale, f"Stale dependency edge in modules.dep: {module}")
        require(not absent,
                f"Missing dependency edge in modules.dep: {module}")
    # Android loads the dependency tokens from right to left. Siblings
    # may be ordered differently by depmod and the standalone packager.
    for module, deps in mapping.items():
        loaded = set()
        for dep in reversed(deps):
            require(closures[dep] <= loaded, f"Late prerequisite in modules.dep: {module}")
            loaded.add(dep)
    return mapping


def _check_aliases(text, autoload):
    names = {phase4.modname(path) for path in MODULES}
    startup = {phase4.modname(path) for path in autoload}
    ignored = []
    for number, raw in enumerate(text.splitlines(), 1):
        words = raw.partition("#")[0].split()
        if not words:
            continue
        require(len(words) >= 3 and words[0] == "alias" and words[-1] in names,
                f"Invalid modules.alias line {number}")
        if len(words) != 3:
            # Android libmodprobe skips aliases containing spaces. Report
            # them even when modules.load explicitly requests their owner.
            require(words[-1] in startup, f"Unusable on-demand alias at line {number}")
            ignored.append(" ".join(words[1:]))
    return ignored


def _validate_report(report):
    require(isinstance(report, dict), "Invalid modules.json")
    release = report.get("release")
    require(isinstance(release, str) and RELEASE_RE.fullmatch(release)
            and not release.endswith("-zui12"), "Invalid or non-ROW release")
    require(report.get("profile") == "row", "Expected ROW bundle")
    require(report.get("wifi") == row.WLAN_MODULE, "Unexpected Wi-Fi module")

    checks = report.get("modules")
    require(isinstance(checks, dict) and set(checks) == MODULES,
            "Unexpected modules.json module set")
    dependencies = report.get("dependencies")
    require(isinstance(dependencies, dict) and set(dependencies) == MODULES,
            "Unexpected dependency set")
    signatures = report.get("signatures")
    sigmodules = None
    if signatures is not None:
        require(isinstance(signatures, dict), "Invalid signatures record")
        sigmodules = signatures.get("modules")
        require(isinstance(sigmodules, dict) and set(sigmodules) == MODULES,
                "Unexpected signature module set")

    autoload = report.get("autoload")
    require(isinstance(autoload, list)
            and autoload == list(module_order.AUTOLOAD_ORDER),
            "Unexpected audio autoload order")
    require(len(autoload) == 32 and row.WLAN_MODULE not in autoload,
            "Wi-Fi must not be autoloaded")

    depmap = {}
    for path in MODULES:
        values = dependencies[path]
        require(isinstance(values, list)
                and all(isinstance(item, str) for item in values),
                f"Invalid dependencies for {path}")
        require(len(set(values)) == len(values),
                f"Duplicate dependency for {path}")
        require(all(item in MODULES for item in values),
                f"Unknown dependency for {path}")
        require(path not in values, f"Self dependency for {path}")
        depmap[path] = list(values)

    closures = {}

    def closure(path, active):
        if path in closures:
            return closures[path]
        require(path not in active, f"Dependency cycle involving {path}")
        active.add(path)
        result = set()
        for dep in depmap[path]:
            result.add(dep)
            result.update(closure(dep, active))
        active.remove(path)
        closures[path] = result
        return result

    for path in sorted(MODULES):
        closure(path, set())

    hashes = {}
    for path in sorted(MODULES):
        check = checks[path]
        if isinstance(check, dict):
            digest = check.get("sha256")
            if "imports" in check:
                require(isinstance(check["imports"], int)
                        and not isinstance(check["imports"], bool)
                        and check["imports"] >= 0,
                        f"Invalid import count for {path}")
            if "resolved" in check:
                resolved = check["resolved"]
                require(isinstance(resolved, list) and resolved
                        and all(isinstance(item, str) for item in resolved),
                        f"Invalid resolution for {path}")
                require(len(set(resolved)) == len(resolved),
                        f"Duplicate resolution entry for {path}")
                require(all(item in MODULES for item in resolved),
                        f"Unknown resolved module for {path}")
                require(resolved[-1] == path,
                        f"Resolution does not end in {path}")
                loaded = set()
                for item in resolved:
                    require(set(depmap[item]) <= loaded,
                            f"Incomplete resolution for {path}")
                    loaded.add(item)
                require(set(resolved) == {path} | closures[path],
                        f"Inconsistent resolution for {path}")
        else:
            digest = check
        require(isinstance(digest, str)
                and re.fullmatch(r"[0-9a-f]{64}", digest) is not None,
                f"Invalid SHA-256 for {path}")
        if sigmodules is not None:
            require(sigmodules[path] == digest,
                    f"Signature digest mismatch for {path}")
        hashes[path] = digest

    seen = set()
    for item in autoload:
        require(set(depmap[item]) <= seen,
                f"Incomplete audio boot chain for {item}")
        seen.add(item)
    return release, hashes, depmap, closures, list(autoload)


def verify(bundle: Path, vendor: Path) -> dict:
    """Validate vendor modules and return non-sensitive counts and load order."""
    bundle = Path(bundle)
    vendor = Path(vendor)
    bundle_dirs = _safe_dir(bundle, phase4.VENDOR.parts, "bundle modules")
    vendor_dirs = _safe_dir(vendor, Path("lib/modules").parts,
                            "vendor modules")

    bundle_expected = {
        f"{phase4.VENDOR.as_posix()}/{name}" for name in MODULE_BY_NAME
    }
    vendor_expected = {f"lib/modules/{name}" for name in MODULE_BY_NAME}
    bundle_found = _find_modules(bundle, "bundle")
    vendor_found = _find_modules(vendor, "vendor")
    require(bundle_found == bundle_expected,
            f"Unexpected bundle .ko set: missing "
            f"{sorted(bundle_expected - bundle_found)}, extra "
            f"{sorted(bundle_found - bundle_expected)}")
    require(vendor_found == vendor_expected,
            f"Unexpected vendor .ko set: missing "
            f"{sorted(vendor_expected - vendor_found)}, extra "
            f"{sorted(vendor_found - vendor_expected)}")

    report_path = bundle / "modules.json"
    _regular(report_path, "modules.json")
    try:
        report = json.loads(report_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        raise ValueError("Invalid modules.json") from exc
    release, hashes, depmap, closures, autoload = _validate_report(report)

    for directory in (bundle_dirs, vendor_dirs):
        for entry in directory.iterdir():
            require(entry.name in METADATA or entry.name in MODULE_BY_NAME,
                    f"Unexpected file in module directory: {entry.name}")

    metadata = {}
    for name in METADATA:
        bundle_path = bundle_dirs / name
        vendor_path = vendor_dirs / name
        _regular(bundle_path, f"bundle {name}")
        _regular(vendor_path, f"vendor {name}")
        try:
            bundle_data = bundle_path.read_bytes()
            vendor_data = vendor_path.read_bytes()
        except OSError as exc:
            raise ValueError(f"Unreadable {name}") from exc
        require(bundle_data == vendor_data,
                f"{name} differs from trusted bundle")
        metadata[name] = bundle_data

    try:
        dep_text = metadata["modules.dep"].decode("utf-8")
        load_text = metadata["modules.load"].decode("utf-8")
        aliases = _check_aliases(metadata["modules.alias"].decode("utf-8"), autoload)
    except UnicodeError as exc:
        raise ValueError("Unreadable module metadata") from exc
    depmap_from_dep = _read_dep(dep_text, closures)
    require(len(depmap_from_dep) == len(MODULES),
            "Unexpected modules.dep entry count")

    expected_load = [Path(path).stem for path in autoload]
    load_lines = []
    for raw in load_text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.endswith(".ko"):
            line = line[:-3]
        load_lines.append(line)
    require(load_lines == expected_load,
            "Unexpected modules.load audio order")
    require(Path(row.WLAN_MODULE).stem not in load_lines,
            "Wi-Fi must not be autoloaded")

    signed = 0
    for basename, path in sorted(MODULE_BY_NAME.items()):
        bundle_path = bundle_dirs / basename
        vendor_path = vendor_dirs / basename
        _regular(bundle_path, f"bundle module {path}")
        _regular(vendor_path, f"vendor module {path}")
        try:
            data = bundle_path.read_bytes()
            vendor_digest = phase4.sha(vendor_path)
        except OSError as exc:
            raise ValueError(f"Unable to read module {path}") from exc
        module_signatures._split_signed_module(data, path)
        digest = hashlib.sha256(data).hexdigest()
        require(digest == hashes[path],
                f"SHA-256 mismatch in trusted bundle for {path}")
        require(vendor_digest == digest,
                f"Vendor module differs from trusted bundle: {path}")
        signed += 1

    _regular(bundle / "load-order.txt", "load-order.txt")
    order = (bundle / "load-order.txt").read_text().splitlines()
    phase4.check_order(dict(order=order, dependencies=depmap, autoload=autoload))
    return {
        "release": release,
        "profile": "row",
        "module_count": len(MODULES),
        "signed_count": signed,
        "sha256_count": len(MODULES),
        "metadata_count": len(METADATA),
        "modules_dep_count": len(depmap_from_dep),
        "dependency_edges": sum(len(values) for values in depmap.values()),
        "autoload_count": len(autoload),
        "wlan_autoload": False,
        "android_ignored_aliases": aliases,
        "order": order,
        "autoload": autoload,
    }
