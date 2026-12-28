#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check an offline TB-J706F ROW vendor filesystem against its ROM kernel."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import module_signatures
import phase4
import row

LOADER = "init.j706f-audio-modules.rc"
ADSP = "/sys/kernel/boot_adsp/boot"
LOAD = "/vendor/lib/modules/modules.load"
EXEC = ("exec", "u:r:vendor_modprobe:s0", "--", "/vendor/bin/modprobe", "--all=" + LOAD)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def regular(root, path):
    target = root / path
    require(target.is_file() and target.resolve() == root.resolve() / path,
            f"Missing or linked {path}")
    return target


def statements(text):
    """Extract the simple actions and service options used in these pinned files."""
    section = ()
    for line in text.replace("\\\n", " ").splitlines():
        words = tuple(line.partition("#")[0].split())
        if not words:
            continue
        if words[0] in ("on", "service", "import"):
            section = words
        else:
            yield section, words


def check_schedule(platform, files, fstab):
    triggers = [cmd[1] for action, cmd in statements(platform)
                if action == ("on", "late-init") and len(cmd) == 2 and cmd[0] == "trigger"]
    required = ("fs", "late-fs", "post-fs-data", "early-boot", "boot")
    require([t for t in triggers if t in required] == list(required), "Platform trigger order")
    require(any(a == ("on", "boot") and c == ("class_start", "core")
                for a, c in statements(platform)), "Missing core class startup")
    rows = [line.split("#", 1)[0].split() for line in fstab.splitlines()]
    mounts = {}
    for mount in ("/vendor", "/vendor/firmware_mnt", "/vendor/dsp"):
        matches = [r for r in rows if len(r) >= 5 and r[1] == mount]
        require(len(matches) == 1, f"Expected one {mount} mount")
        mounts[mount] = matches[0]
    vendor = mounts["/vendor"]
    require(vendor[0] == "vendor" and vendor[2] == "ext4" and
            "ro" in vendor[3].split(",") and
            {"first_stage_mount", "logical", "avb", "slotselect", "wait"} <= set(vendor[4].split(",")),
            "Expected first-stage verified vendor")
    for mount, source in (("/vendor/firmware_mnt", "modem"), ("/vendor/dsp", "dsp")):
        r = mounts[mount]
        require(r[0] == "/dev/block/by-name/" + source and "ro" in r[3].split(",")
                and "wait" in r[4].split(","), f"Unexpected {mount} source or options")

    loaders, writes, phases, core = [], [], [], set()
    for name, text in files.items():
        for action, cmd in statements(text):
            entry = (name, action, cmd)
            if any(arg.endswith("/modprobe") or arg == "modprobe" or LOAD in arg for arg in cmd):
                loaders.append(entry)
            if cmd[0] == "insmod" and any("/vendor/lib/modules/" in arg for arg in cmd):
                raise ValueError("Unexpected direct vendor module insertion")
            if cmd[0] == "write" and ADSP in cmd:
                writes.append(entry)
            if cmd[0] == "mount_all" and "/vendor/etc/fstab.qcom" in cmd:
                phases.append(entry)
            if name == "init.j706f-dsp.rc" and action[:1] == ("service",) and cmd == ("class", "core"):
                core.add(action[1])
    require(loaders == [(LOADER, ("on", "early-init"), EXEC)], "Unexpected module loader")
    board = "hw/init.qcom.rc"
    require(phases == [(board, ("on", event), ("mount_all", "/vendor/etc/fstab.qcom", opt))
                       for event, opt in (("fs", "--early"), ("late-fs", "--late"))],
            "Missing or unexpected firmware mount actions")
    require(writes == [(board, ("on", "early-boot"), ("write", ADSP, "1"))],
            "Expected a single early-boot ADSP request")
    require({"vendor.pd_mapper", "vendor.per_mgr", "vendor.sensors.qti"} <= core,
            "Unexpected DSP service classes")
    return ["first_stage_mount", "early-init:modprobe", "fs", "late-fs",
            "early-boot:adsp_request", "boot:core"]


def init_order(vendor, platform):
    root = vendor / "etc/init"
    files = {str(p.relative_to(root)): regular(vendor, p.relative_to(vendor)).read_text()
             for p in sorted(root.rglob("*.rc"))}
    toolbox = regular(vendor, "bin/toolbox")
    loader = vendor / "bin/modprobe"
    require(loader.is_symlink() and loader.readlink() == Path("toolbox") and
            toolbox.stat().st_mode & 0o111 and toolbox.read_bytes().startswith(b"\x7fELF"),
            "Missing vendor toolbox modprobe")
    return check_schedule(platform.read_text(), files, regular(vendor, "etc/fstab.qcom").read_text())


def check_signatures(bundle, vendor, report):
    release = report["release"]
    require(report["profile"] == "row" and
            re.fullmatch(r"4\.14\.357-revanta\.\d{4}\.\d{1,2}\.\d+", release),
            "Expected the ROW ROM kernel")
    require(phase4.manifest(bundle) == regular(bundle, "SHA256SUMS").read_text(),
            "Stale kernel bundle")
    image = gzip.decompress(regular(bundle, "Image.gz").read_bytes())
    require(hashlib.sha256(image).hexdigest() == report["image_sha256"] and
            f"Linux version {release} (builder@localhost)".encode() in image,
            "Kernel image mismatch")
    config = regular(bundle, ".config").read_bytes()
    require(row.config_of(image) == config and b"CONFIG_RD_XZ=y" in config.splitlines()
            and b"CONFIG_MODULE_SIG_FORCE=y" in config.splitlines(), "Kernel configuration mismatch")
    row.check_profile(config, "row", release)
    row.check_revanta_config(config, "m", "m", "m")
    with tempfile.TemporaryDirectory() as temp:
        out = Path(temp)
        boot = out / "arch/arm64/boot"
        boot.mkdir(parents=True)
        (boot / "Image").write_bytes(image)
        (out / "certs").mkdir()
        shutil.copyfile(regular(bundle, "signing_key.x509"), out / "certs/signing_key.x509")
        for path in phase4.MODULES:
            target = out / "modinst/lib/modules" / release / "kernel" / path
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(regular(vendor, Path("lib/modules") / target.name), target)
        signed = module_signatures.verify_signatures(out, release, sorted(phase4.MODULES))
    require(signed == report["signatures"], "Installed signature inventory mismatch")
    return signed["cert_sha256"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, help="trusted ROM kernel bundle directory")
    parser.add_argument("vendor", type=Path, help="root of the extracted vendor partition")
    parser.add_argument("--platform-init", required=True, type=Path, help="system/core/rootdir/init.rc")
    args = parser.parse_args()
    import vendor_modules
    report = json.loads(regular(args.bundle, "modules.json").read_text())
    result = dict(release=report["release"], module_checks=vendor_modules.verify(args.bundle, args.vendor),
                  certificate_sha256=check_signatures(args.bundle, args.vendor, report),
                  init_order=init_order(args.vendor, args.platform_init),
                  adsp_runtime_verified=False)
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, ValueError) as error:
        raise SystemExit(str(error)) from error
