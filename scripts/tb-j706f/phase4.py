#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Stage and verify an isolated Revanta FCM 7 module distribution."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile

if __package__:
    from . import row
else:
    import row


def kernel_version():
    makefile = (Path(__file__).resolve().parents[2] / "Makefile").read_text()
    fields = dict(re.findall(r"^(VERSION|PATCHLEVEL|SUBLEVEL)[ \t]*=[ \t]*([0-9]+)[ \t]*$",
                             makefile, re.MULTILINE))
    return ".".join(fields[k] for k in ("VERSION", "PATCHLEVEL", "SUBLEVEL"))


MODULES = row.MODULAR_MODULES
VERSION = kernel_version()
RELEASE_RE = re.compile(re.escape(VERSION) + r"[.-]revanta\.\d{4}\.\d{1,2}\.\d{1,9}(?:-zui12)?")
VENDOR = Path("vendor/lib/modules")
PRIVACY = re.compile(
    rb"/(?:home|Users)/|j706f-rtc|-----BEGIN [A-Z0-9 ]*PRIVATE KEY|"
    rb"(?:androidboot\.serialno|ro\.(?:boot\.)?serialno)=[^\x00\s]+|"
    rb"pearl_boot_audit|cirrus_cs35l41\.solo\x00"
)


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def scan(data, name):
    if Path(name).name == "cirrus_cs35l41.ko":
        require(not re.search(rb"\x00(?:parm|parmtype)=solo:", data),
                "Unexpected amplifier isolation parameter")
    require(not PRIVACY.search(data), f"Private or diagnostic content in {name}")


def check_production_config(config, release, profile):
    row.check_profile(config, profile, release)
    row.check_revanta_config(config, "m", "m", "m")
    lines = set(config.splitlines())
    for key in ("TB_J706F_AUDIO_DIAG", "TB_J706F_RAM_AUDIT", "CFI_PERMISSIVE",
                "MODULE_FORCE_LOAD", "MODULE_COMPRESS"):
        require(b"CONFIG_" + key.encode() + b"=y" not in lines, f"Unexpected {key}")
    for key in ("MODVERSIONS", "MODULES", "MODULE_UNLOAD", "MODULE_SIG_FORCE",
                "MODULE_SIG_ALL", "MODULE_SIG_SHA512", "IKCONFIG", "IKHEADERS"):
        require(b"CONFIG_" + key.encode() + b"=y" in lines, f"Missing {key}")
    require(b"CONFIG_KALLSYMS=y" in lines and b"CONFIG_KALLSYMS_ALL=y" not in lines,
            "Expected function symbols only on production module builds")
    require(b"CONFIG_TB_J706F_RAMOOPS=y" in lines, "Missing TB_J706F_RAMOOPS")
    scan(config, ".config")


def check_image(image, config, release):
    scan(image, "Image")
    require(f"Linux version {release} (builder@j706f.local)".encode() in image,
            "Unexpected build identity or release")
    require(row.config_of(image) == config, "Embedded configuration mismatch")


def check_kheaders(image, archive):
    require(archive and archive in image, "Embedded kheaders mismatch")
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:xz") as headers:
        has_header = False
        for entry in headers:
            require(entry.uid == entry.gid == 0 and not entry.uname and not entry.gname,
                    "Non-numeric or non-root kheaders owner")
            require(entry.mtime == 0, "Unexpected kheaders timestamp")
            has_header |= entry.isfile() and entry.name.endswith(".h")
        require(has_header, "Missing kernel headers")


def read_config(out, release, profile):
    config = (out / ".config").read_bytes()
    check_production_config(config, release, profile)
    row.a17.verify(out, config, "fcm7", True)
    image = (out / "arch/arm64/boot/Image").read_bytes()
    check_image(image, config, release)
    check_kheaders(image, (out / "kernel/kheaders_data.tar.xz").read_bytes())
    require(gzip.decompress((out / "arch/arm64/boot/Image.gz").read_bytes()) == image,
            "Compressed image mismatch")
    return image


def modname(path):
    return Path(path).stem.replace("-", "_")


def check_order(plan):
    order = plan["order"]
    deps = plan["dependencies"]
    require(len(order) == len(MODULES) and set(order) == set(deps) == MODULES,
            "Expected a permutation of the in-tree modules")
    seen = set()
    for item in order:
        require(set(deps[item]) <= seen, f"Missing or late dependency of {item}")
        seen.add(item)
    audio = row.AUDIO_MODULES | row.AMP_MODULES
    require(set(plan["autoload"]) == audio and len(plan["autoload"]) == len(audio),
            "Unexpected audio autoload set")
    seen.clear()
    for item in plan["autoload"]:
        require(set(deps[item]) <= seen, f"Incomplete audio boot chain for {item}")
        seen.add(item)
    for seq in (order, plan["autoload"]):
        names = [modname(x) for x in seq]
        for before, after in (("cirrus_wm_adsp", "cirrus_cs35l41"),
                              ("cirrus_cs35l41", "machine_dlkm"),
                              ("apr_dlkm", "adsp_loader_dlkm"),
                              ("adsp_loader_dlkm", "machine_dlkm")):
            require(names.index(before) < names.index(after), f"{before} must precede {after}")


def symbols(out):
    rows = {}
    for line in (out / "Module.symvers").read_text().splitlines():
        crc, name, owner, *_ = line.split()
        require(name not in rows and int(crc, 16), f"Duplicate or invalid export {name}")
        rows[name] = int(crc, 16), owner
    return rows


def run(*cmd):
    env = dict(os.environ, LC_ALL="C")
    env.pop("MODPROBE_OPTIONS", None)
    return subprocess.check_output(cmd, text=True, env=env)


def check_imports(path, exports):
    # modprobe reads the installed ELF __versions section without loading it.
    versions = {}
    providers = set()
    for line in run("modprobe", "--show-modversions", path).splitlines():
        crc, name = line.split()
        require(name not in versions and name in exports, f"Invalid import {name} in {path.name}")
        versions[name] = int(crc, 16)
        want, owner = exports[name]
        require(versions[name] == want, f"CRC mismatch for {name} in {path.name}")
        if owner != "vmlinux":
            providers.add(modname(owner.removesuffix(".lto") + ".ko"))
    require("module_layout" in versions, f"No module_layout in {path.name}")
    return len(versions), providers


def resolve(root, release, module):
    """Resolve via the staged binary kmod indexes, never the host's modules."""
    directory = root / "lib/modules" / release / "kernel"
    result = []
    output = run("modprobe", "-C", "/dev/null", "-d", root, "-S", release,
                 "--show-depends", "--", modname(module))
    for line in output.splitlines():
        action, path = line.split()
        require(action == "insmod", f"Unexpected action for {module}")
        item = Path(path).resolve().relative_to(directory).as_posix()
        require(item in MODULES and item not in result, f"Bad resolution of {module}")
        result.append(item)
    require(result and result[-1] == module, f"Wrong module resolved for {module}")
    return result


def verify_links(out, release, plan):
    root = out / "modinst"
    directory = root / "lib/modules" / release / "kernel"
    exports = symbols(out)
    checks = {}
    for item in plan["order"]:
        path = directory / item
        scan(path.read_bytes(), item)
        count, providers = check_imports(path, exports)
        expected = {modname(x) for x in plan["dependencies"][item]}
        require(providers == expected, f"Symbol providers disagree for {item}")
        sequence = resolve(root, release, item)
        loaded = set()
        for name in sequence:
            require(set(plan["dependencies"][name]) <= loaded, f"modprobe order for {item}")
            loaded.add(name)
        require(loaded == {item} | {dep for direct in plan["dependencies"][item]
                                  for dep in checks[direct]["resolved"]},
                f"Unexpected transitive dependencies of {item}")
        checks[item] = {"imports": count, "resolved": sequence, "sha256": sha(path)}
    return checks


def vendor_metadata(plan, checks):
    def vendor_path(item):
        return str(Path("/") / VENDOR / Path(item).name)

    # Android modprobe uses absolute paths with the dependency nearest to
    # the requested module first. Reverse the resolved insertion sequence.
    deps = []
    for name in plan["order"]:
        required = checks[name]["resolved"][:-1]
        deps.append(vendor_path(name) + ":" + "".join(" " + vendor_path(d)
                                                      for d in reversed(required)))
    return {"modules.load": "".join(Path(x).stem + "\n" for x in plan["autoload"]),
            "modules.dep": "\n".join(deps) + "\n"}


def manifest(root):
    result = {}
    for path in sorted(root.rglob("*")):
        require(not path.is_symlink(), "Symlink in distribution")
        if not path.is_dir():
            require(path.is_file(), "Non-regular payload")
            name = path.relative_to(root).as_posix()
            if name != "SHA256SUMS":
                result[name] = sha(path)
    return "".join(f"{digest}  {name}\n" for name, digest in result.items())


# The ROW v2 boot header leaves this much space between the compressed
# kernel and the ramdisk. Both offsets are multiples of the 4 KiB page.
KERNEL_SPACE = 0x01000000 - 0x8000


def package_image(boot, dest):
    raw = boot / "Image"
    compressed = boot / "Image.gz"
    if compressed.stat().st_size <= KERNEL_SPACE:
        shutil.copyfile(compressed, dest)
    else:
        with raw.open("rb") as source, dest.open("wb") as output:
            subprocess.run(["libdeflate-gzip", "-12", "-c"], stdin=source,
                           stdout=output, check=True)
    require(dest.stat().st_size <= KERNEL_SPACE, "Kernel overlaps the ROW ramdisk")
    require(gzip.decompress(dest.read_bytes()) == raw.read_bytes(), "Packaged Image changed")
    print("Compressed kernel", dest.stat().st_size, "bytes, limit", KERNEL_SPACE)


def write_package(out, dest, profile, release, plan, checks, signatures):
    dest.mkdir()
    kit = Path(__file__).resolve().parent
    for path in (kit.parents[1] / "COPYING", kit / "NOTICE"):
        require(path.is_file() and not path.is_symlink(), f"Missing or invalid {path.name}")
        data = path.read_bytes()
        require(data, f"Empty {path.name}")
        scan(data, path.name)
        (dest / path.name).write_bytes(data)
    stage = out / "modinst/lib/modules" / release
    directory = dest / VENDOR
    directory.mkdir(parents=True)
    for item in plan["order"]:
        shutil.copyfile(stage / "kernel" / item, directory / Path(item).name)
    for name, text in vendor_metadata(plan, checks).items():
        (directory / name).write_text(text)
    for name in ("modules.alias", "modules.softdep"):
        data = (stage / name).read_bytes()
        scan(data, name)
        (directory / name).write_bytes(data)
    (dest / "load-order.txt").write_text("\n".join(plan["order"]) + "\n")
    package_image(out / "arch/arm64/boot", dest / "Image.gz")
    for path in (out / ".config",
                 out / "certs/signing_key.x509", out / "modules.order",
                 out / (profile + "-trees/base-trees.bin"),
                 out / (profile + "-trees/overlay-table.bin")):
        if path.name.endswith(".bin"):
            scan(path.read_bytes(), path.name)
        shutil.copyfile(path, dest / path.name)
    report = dict(release=release, profile=profile, signatures=signatures, modules=checks,
                  dependencies=plan["dependencies"], autoload=plan["autoload"],
                  wifi=row.WLAN_MODULE, image_sha256=sha(out / "arch/arm64/boot/Image"))
    (dest / "modules.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    scan((dest / "modules.json").read_bytes(), "module report")
    (dest / "SHA256SUMS").write_text(manifest(dest))


def compare_packages(actual, expected):
    listing = (expected / "SHA256SUMS").read_text()
    require(actual.is_dir() and not actual.is_symlink() and manifest(actual) == listing and
            (actual / "SHA256SUMS").read_text() == listing, "Stale or modified module package")


def package(out, profile, release, verify):
    if __package__:
        from .module_order import verify_order
        from .module_signatures import verify_signatures
    else:
        from module_order import verify_order
        from module_signatures import verify_signatures

    require(RELEASE_RE.fullmatch(release),
            "Invalid release")
    require((out / "include/config/kernel.release").read_text().strip() == release,
            "Kbuild release mismatch")
    read_config(out, release, profile)
    row.trees(out, False, None, release, profile)
    modules = [s.removeprefix("kernel/") for s in (out / "modules.order").read_text().splitlines()]
    require(len(modules) == len(MODULES) and set(modules) == MODULES, "Unexpected modules.order")
    signatures = verify_signatures(out, release, modules)
    plan = verify_order(out, release, modules)
    check_order(plan)
    checks = verify_links(out, release, plan)
    dest = out / "phase4"
    with tempfile.TemporaryDirectory(dir=None if verify else out) as tmp:
        expected = Path(tmp) / "package"
        write_package(out, expected, profile, release, plan, checks, signatures)
        if verify:
            compare_packages(dest, expected)
        else:
            if dest.exists():
                require(not dest.is_symlink() and (dest / "modules.json").is_file(),
                        "Refusing to replace an unrelated path")
                dest.rename(Path(tmp) / "previous")
            expected.rename(dest)
    print("Verified", release, profile, len(modules), "signed modules,",
          sum(v["imports"] for v in checks.values()), "imports,", len(checks),
          "load plans and", len(plan["autoload"]), "audio modules")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("release")
    parser.add_argument("--dt-profile", choices=("row", "zui12"), required=True)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    package(args.out.resolve(), args.dt_profile, args.release, args.verify)
