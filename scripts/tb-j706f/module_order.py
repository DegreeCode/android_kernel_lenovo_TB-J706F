# SPDX-License-Identifier: GPL-2.0-only
"""Validate installed module metadata and derive a deterministic load order."""
from __future__ import annotations

from collections import Counter
import heapq
import re
import subprocess
from pathlib import Path

if __package__:
    from . import row
else:
    import row


# Composite objects from techpack/audio/Kbuild, in its initialization order.
AUDIO_ORDER = tuple(
    f"techpack/audio/{name}_dlkm.ko"
    for name in """
    wglink q6_pdr q6_notifier snd_event apr adsp_loader q6 usf
    pinctrl_wcd pinctrl_lpi swr swr_ctrl platform native hdmi wcd_spi
    stub wcd_core wcd9xxx wsa881x mbhc wcd934x bolero_cdc wsa_macro
    va_macro rx_macro tx_macro wcd937x wcd937x_slave machine
    """.split()
)
# sound/ precedes techpack/ in the top-level link order.  Keep the WM ADSP
# library ahead of the CS35L41 codec and both ahead of the SM6150 machine.
AMP_ORDER = (
    "sound/soc/codecs/cs35l41/cirrus_wm_adsp.ko",
    "sound/soc/codecs/cs35l41/cirrus_cs35l41.ko",
)
AUTOLOAD_ORDER = AMP_ORDER + AUDIO_ORDER
AUTOLOAD_SET = frozenset(AUTOLOAD_ORDER)
EXPECTED_MODULES = (
    frozenset(row.REVANTA_MODULES)
    | {row.WLAN_MODULE}
    | frozenset(row.AUDIO_MODULES)
    | frozenset(row.AMP_MODULES)
)

_MODINFO = re.compile(rb"(?:\A|[\x00\n])(depends|name|softdep|alias)=([^\x00\n]*)")


def _canonical_path(raw: str) -> str:
    """Return a kernel-relative module path, accepting a kernel/ prefix."""
    if not isinstance(raw, str):
        raise ValueError("Module path must be a string")
    text = raw.strip()
    if not text or "\x00" in text or "\\" in text or text.startswith("/"):
        raise ValueError(f"Invalid module path: {raw!r}")
    parts = [part for part in text.split("/") if part not in ("", ".")]
    if not parts or ".." in parts:
        raise ValueError(f"Invalid module path: {raw!r}")
    if parts[0] == "kernel":
        parts = parts[1:]
    path = "/".join(parts)
    if not path.endswith(".ko") or path == ".ko":
        raise ValueError(f"Invalid module path: {raw!r}")
    return path


def _name_key(raw: str) -> str:
    """Normalize a module name or path-like name for dependency lookup."""
    if not isinstance(raw, str):
        raise ValueError("Module name must be a string")
    text = raw.strip()
    if not text or "\x00" in text or "\\" in text or text.startswith("/"):
        raise ValueError(f"Invalid module name: {raw!r}")
    if "/" in text:
        parts = [part for part in text.split("/") if part not in ("", ".")]
        if not parts or ".." in parts:
            raise ValueError(f"Invalid module name: {raw!r}")
        text = parts[-1]
    if text.endswith(".ko"):
        text = text[:-3]
    if not text:
        raise ValueError(f"Invalid module name: {raw!r}")
    return text.replace("-", "_")


def _modinfo_section(path: Path) -> bytes:
    """Have kmod select the ELF section; never scan arbitrary module bytes."""
    data = subprocess.check_output(["modinfo", "-0", str(path)])
    fields = []
    for item in data.split(b"\0"):
        match = re.fullmatch(rb"(depends|name|softdep|alias)(?:=|:\s*)([^\n]*)", item)
        if match:
            fields.append(match[1] + b"=" + match[2].strip())
    return b"\0".join(fields)


def _modinfo(path: Path, label: str):
    depends = None
    names = []
    softdeps = []
    aliases = []
    for match in _MODINFO.finditer(_modinfo_section(path)):
        key = match.group(1).decode("ascii")
        value = match.group(2).decode("ascii", "replace")
        if key == "depends":
            if depends is not None:
                raise ValueError(f"Duplicate modinfo depends in {label}")
            depends = value
        elif key == "name":
            names.append(value)
        elif key == "alias":
            aliases.append(value)
        else:
            softdeps.append(value)
    if len(names) > 1:
        raise ValueError(f"Duplicate modinfo name in {label}")
    if not names or _name_key(names[0]) != _name_key(label) or depends is None:
        raise ValueError(f"Missing or inconsistent .modinfo in {label}")
    return names[0], depends.split(","), softdeps, aliases


def _depends_keys(value: str, label: str) -> list[str]:
    if not value.strip():
        return []
    keys = []
    seen = set()
    for item in value.split(","):
        token = item.strip()
        if not token:
            raise ValueError(f"Malformed depends in {label}")
        key = _name_key(token)
        if key in seen:
            raise ValueError(f"Duplicate dependency {token} in {label}")
        seen.add(key)
        keys.append(key)
    return keys


def _softdep_rules(value: str, label: str) -> list[tuple[str, str]]:
    rules = []
    mode = None
    for token in value.split():
        if token in ("pre:", "post:"):
            mode = token[:-1]
            continue
        if token.startswith("pre:") and len(token) > 4:
            mode, token = "pre", token[4:]
        elif token.startswith("post:") and len(token) > 5:
            mode, token = "post", token[5:]
        if mode not in ("pre", "post"):
            raise ValueError(f"Malformed softdep in {label}: {value!r}")
        rules.append((mode, _name_key(token)))
    return rules


def _read_modules_dep(path: Path, expected: set[str]) -> dict[str, list[str]]:
    if not path.is_file():
        raise ValueError(f"Missing modules.dep: {path}")
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeError) as exc:
        raise ValueError(f"Unreadable modules.dep: {path}") from exc
    mapping: dict[str, list[str]] = {}
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if ":" not in line:
            raise ValueError(f"Malformed modules.dep line {number}")
        left, right = line.split(":", 1)
        module = _canonical_path(left)
        if module in mapping:
            raise ValueError(f"Duplicate modules.dep entry for {module}")
        deps = []
        seen = set()
        for token in right.split():
            dep = _canonical_path(token)
            if dep in seen:
                raise ValueError(f"Duplicate modules.dep dependency {dep} for {module}")
            seen.add(dep)
            deps.append(dep)
        mapping[module] = deps
    missing = sorted(expected - set(mapping))
    extra = sorted(set(mapping) - expected)
    if missing or extra:
        raise ValueError(
            f"Missing modules.dep entries {missing}, "
            f"stale modules.dep entries {extra}"
        )
    return mapping


def verify_order(out: Path, release: str, modules: list[str]) -> dict:
    """Check installed modules.dep against modinfo and return load order JSON.

    ``modules`` contains the kernel-relative paths from modules.order.  All
    paths returned by this function are relative to
    ``out/modinst/lib/modules/<release>/kernel``.  The verifier only reads
    files under the output directory.
    """
    if (not isinstance(release, str) or not release or release in (".", "..")
            or "/" in release or "\\" in release or "\x00" in release):
        raise ValueError(f"Invalid module release: {release!r}")
    if isinstance(modules, (str, bytes)):
        raise ValueError("Module list must not be a string")
    try:
        supplied = list(modules)
    except TypeError as exc:
        raise ValueError("Module list must be iterable") from exc
    if not all(isinstance(item, str) for item in supplied):
        raise ValueError("Module paths must be strings")

    canonical = []
    seen_modules: set[str] = set()
    for item in supplied:
        path = _canonical_path(item)
        if path in seen_modules:
            raise ValueError(f"Duplicate module: {path}")
        seen_modules.add(path)
        canonical.append(path)
    missing = sorted(EXPECTED_MODULES - seen_modules)
    extra = sorted(seen_modules - EXPECTED_MODULES)
    if missing or extra:
        raise ValueError(f"Missing modules {missing}, unexpected modules {extra}")

    base = Path(out) / "modinst" / "lib" / "modules" / release
    root = base / "kernel"
    installed = (
        {path.relative_to(root).as_posix() for path in root.rglob("*.ko")
         if path.is_file()}
        if root.is_dir() else set()
    )
    missing_installed = sorted(seen_modules - installed)
    extra_installed = sorted(installed - seen_modules)
    if missing_installed or extra_installed:
        raise ValueError(
            f"Missing installed modules {missing_installed}, "
            f"unexpected installed modules {extra_installed}"
        )

    name_to_path: dict[str, str] = {}
    raw_depends = {}
    modinfo_softdeps = {}
    indexes = {"modules.alias": [], "modules.softdep": []}
    for path in sorted(seen_modules):
        name, depends, softdeps, aliases = _modinfo(root / path, path)
        raw_depends[path] = _depends_keys(",".join(depends), path)
        modinfo_softdeps[path] = softdeps
        key = _name_key(name)
        if key in name_to_path:
            raise ValueError(f"Duplicate module name {key}")
        name_to_path[key] = path
        indexes["modules.alias"].extend(f"alias {alias} {key}" for alias in aliases)
        indexes["modules.softdep"].extend(f"softdep {key} {rule}" for rule in softdeps)

    hard_deps: dict[str, list[str]] = {}
    for path in sorted(seen_modules):
        deps = []
        for key in raw_depends[path]:
            target = name_to_path.get(key)
            if target is None:
                raise ValueError(
                    f"Missing dependency module {key} required by {path}"
                )
            if target in deps:
                raise ValueError(f"Duplicate dependency {target} for {path}")
            deps.append(target)
        hard_deps[path] = deps

    depmap = _read_modules_dep(base / "modules.dep", seen_modules)
    for path in sorted(seen_modules):
        listed = depmap[path]
        for dep in listed:
            if dep not in seen_modules:
                raise ValueError(f"Missing dependency module {dep} for {path}")
        listed_set = set(listed)
        # depmod expands the transitive closure, .modinfo lists direct imports.
        expected_set = set()
        pending = list(hard_deps[path])
        while pending:
            parent = pending.pop()
            if parent == path:
                raise ValueError(f"Dependency cycle involving {path}")
            if parent not in expected_set:
                expected_set.add(parent)
                pending.extend(hard_deps[parent])
        stale = sorted(listed_set - expected_set)
        missing_edges = sorted(expected_set - listed_set)
        if stale:
            raise ValueError(
                f"Stale dependency edge in modules.dep: {path} -> "
                + ", ".join(stale)
            )
        if missing_edges:
            raise ValueError(
                f"Missing dependency edge in modules.dep: {path} -> "
                + ", ".join(missing_edges)
            )

    soft_edges: list[tuple[str, str]] = []
    for path in sorted(seen_modules):
        for value in modinfo_softdeps[path]:
            for mode, key in _softdep_rules(value, path):
                target = name_to_path.get(key)
                if target is None:
                    continue
                if mode == "pre":
                    soft_edges.append((target, path))
                else:
                    soft_edges.append((path, target))

    # Aliases may contain spaces. Compare complete depmod records, and
    # derive ordering constraints only from the authenticated ELF metadata.
    for filename, records in indexes.items():
        index = base / filename
        if index.is_symlink() or not index.is_file():
            raise ValueError(f"Missing or linked {filename}")
        actual = [line for line in index.read_text().splitlines()
                  if line.strip() and not line.startswith("#")]
        if Counter(actual) != Counter(records):
            raise ValueError(f"Stale {filename} entries")

    edges = {path: set() for path in seen_modules}
    indegree = {path: 0 for path in seen_modules}

    def add_edge(before: str, after: str):
        if after not in edges[before]:
            edges[before].add(after)
            indegree[after] += 1

    for path in sorted(seen_modules):
        for dep in hard_deps[path]:
            add_edge(dep, path)
    for before, after in soft_edges:
        add_edge(before, after)
    for before, after in zip(AUTOLOAD_ORDER, AUTOLOAD_ORDER[1:]):
        add_edge(before, after)

    input_index = {path: index for index, path in enumerate(canonical)}
    queue: list[tuple[int, int, str]] = []
    for path in seen_modules:
        if indegree[path] == 0:
            priority = 1 if path == row.WLAN_MODULE else 0
            heapq.heappush(queue, (priority, input_index[path], path))
    order = []
    while queue:
        _, _, path = heapq.heappop(queue)
        order.append(path)
        for nxt in sorted(edges[path]):
            indegree[nxt] -= 1
            if indegree[nxt] == 0:
                priority = 1 if nxt == row.WLAN_MODULE else 0
                heapq.heappush(queue, (priority, input_index[nxt], nxt))
    if len(order) != len(seen_modules):
        placed = set(order)
        remaining = sorted(path for path in seen_modules if path not in placed)
        raise ValueError(f"Dependency cycle involving {', '.join(remaining)}")

    return {
        "order": order,
        "autoload": [path for path in order if path in AUTOLOAD_SET],
        "dependencies": {
            path: sorted(hard_deps[path]) for path in sorted(seen_modules)
        },
    }
