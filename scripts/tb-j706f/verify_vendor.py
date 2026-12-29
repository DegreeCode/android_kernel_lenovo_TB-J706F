#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check an offline TB-J706F ROW vendor filesystem against its ROM kernel."""
import argparse
from collections import Counter
import gzip
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import module_signatures
import vendor_modules
import phase4
import row

LOADER = "init.j706f-audio-modules.rc"
ADSP = "/sys/kernel/boot_adsp/boot"
LOAD = "/vendor/lib/modules/modules.load"
DSP_SERVICES = {"vendor.pd_mapper", "vendor.per_mgr", "vendor.sensors.qti"}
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
        words = tuple(shlex.split(line, comments=True))
        if not words:
            continue
        if words[0] in ("on", "service", "import"):
            section = words
            if words[0] != "on":
                yield section, words
        else:
            yield section, words


def check_import(cmd, files, platform):
    """Vendor imports must already be covered by the extracted init tree."""
    require(len(cmd) == 2, "Invalid init import")
    path = cmd[1]
    if platform and (path.startswith("/system/") or path.startswith("/init.")):
        return  # Platform dependencies are outside this vendor check.
    path = path.replace("${ro.hardware}", "qcom")
    prefix = "/vendor/etc/init/"
    require(path.startswith(prefix) and path[len(prefix):] in files,
            f"Uninspected init import: {path}")


def check_schedule(platform, files, fstab):
    platform_actions = list(statements(platform))
    triggers = [cmd[1] for action, cmd in platform_actions
                if action == ("on", "late-init") and len(cmd) == 2 and cmd[0] == "trigger"]
    required = ("fs", "late-fs", "post-fs-data", "early-boot", "boot")
    require([t for t in triggers if t in required] == list(required), "Platform trigger order")
    rows = [line.split("#", 1)[0].split() for line in fstab.splitlines()]
    mounts = {}
    for mount, fs in (("/vendor", "ext4"), ("/vendor/firmware_mnt", "vfat"), ("/vendor/dsp", "ext4")):
        matches = [r for r in rows if len(r) >= 5 and r[1] == mount]
        require(len(matches) == 1, f"Expected one {mount} mount")
        entry = matches[0]
        options = set(entry[3].split(","))
        flags = set(entry[4].split(","))
        require(entry[2] == fs and "ro" in options and "rw" not in options and
                {"wait", "slotselect"} <= flags and "slotselect_other" not in flags,
                f"Unexpected {mount} type or options")
        mounts[mount] = entry
    vendor = mounts["/vendor"]
    require(vendor[0] == "vendor" and
            {"first_stage_mount", "logical", "avb"} <= set(vendor[4].split(",")),
            "Expected first-stage verified vendor")
    for mount, source in (("/vendor/firmware_mnt", "modem"), ("/vendor/dsp", "dsp")):
        require(mounts[mount][0] == "/dev/block/by-name/" + source, f"Unexpected {mount} source")

    loaders, writes, phases = [], [], []
    services = {}
    core_starts = []
    sources = [(None, platform_actions)]
    sources.extend((name, statements(text)) for name, text in files.items())
    for name, actions in sources:
        for action, cmd in actions:
            if cmd[0] == "import":
                check_import(cmd, files, name is None)
                continue
            if cmd[0] == "service":
                require(len(cmd) >= 3, "Invalid service declaration")
                if cmd[1] in DSP_SERVICES:
                    require(name == "init.j706f-dsp.rc" and cmd[1] not in services,
                            f"Unexpected DSP service declaration: {cmd[1]}")
                    services[cmd[1]] = []
            elif action[:1] == ("service",) and action[1] in DSP_SERVICES:
                services[action[1]].append(cmd)

            if cmd[0] == "onrestart":
                require(len(cmd) > 1, "Empty onrestart action")
                cmd = cmd[1:]
            if cmd == ("class_start", "core"):
                core_starts.append((name, action))
            entry = (name, action, cmd)
            # Inspect executable invocations, not sysctl writes to .../modprobe.
            if cmd[0] in ("exec", "exec_background", "service", "modprobe", "insmod"):
                args = cmd[2:] if cmd[0] == "service" else cmd
                if any(Path(arg).name == "modprobe" or LOAD in arg for arg in args):
                    loaders.append(entry)
                if any(Path(arg).name == "insmod" for arg in args) and any(
                        "/vendor/lib/modules/" in arg for arg in args):
                    raise ValueError("Unexpected direct vendor module insertion")
            if cmd[0] == "write" and ADSP in cmd:
                writes.append(entry)
            if cmd[0] == "mount_all" and "/vendor/etc/fstab.qcom" in cmd:
                phases.append(entry)
    require(loaders == [(LOADER, ("on", "early-init"), EXEC)], "Unexpected module loader")
    board = "hw/init.qcom.rc"
    # Platform triggers order distinct events, irrespective of their file positions.
    expected = [(board, ("on", event), ("mount_all", "/vendor/etc/fstab.qcom", opt))
                for event, opt in (("fs", "--early"), ("late-fs", "--late"))]
    require(Counter(phases) == Counter(expected),
            "Missing or unexpected firmware mount actions")
    require(writes == [(board, ("on", "early-boot"), ("write", ADSP, "1"))],
            "Expected a single early-boot ADSP request")
    require(core_starts == [(None, ("on", "boot"))], "Unexpected core class startup")
    require(services.keys() == DSP_SERVICES, "Missing DSP services")
    for service, options in services.items():
        classes = [cmd for cmd in options if cmd[0] == "class"]
        require(classes == [("class", "core")] and
                not any(cmd[0] == "disabled" for cmd in options),
                f"Expected enabled core service: {service}")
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
            phase4.RELEASE_RE.fullmatch(release) and release.startswith("4.14.357-") and
            not release.endswith("-zui12"),
            "Expected the ROW ROM kernel")
    require(phase4.manifest(bundle) == regular(bundle, "SHA256SUMS").read_text(),
            "Stale kernel bundle")
    image = gzip.decompress(regular(bundle, "Image.gz").read_bytes())
    require(hashlib.sha256(image).hexdigest() == report["image_sha256"] and
            f"Linux version {release} (builder@localhost)".encode() in image,
            "Kernel image mismatch")
    config = regular(bundle, ".config").read_bytes()
    require(row.config_of(image) == config and b"CONFIG_RD_XZ=y" in config.splitlines(),
            "Kernel configuration mismatch")
    # Older ROM bundles predate both the notices and the Pearl defaults.
    notices = ("COPYING", "NOTICE")
    version = tuple(map(int, release.rsplit(".", 3)[1:]))
    if (version <= (2026, 12, 25) and b"CONFIG_TB_J706F_RAMOOPS" not in config
            and not any((bundle / name).exists() for name in notices)):
        phase4.check_module_config(config, release, "row")
    else:
        phase4.check_production_config(config, release, "row")
        for name in notices:
            require(regular(bundle, name).stat().st_size, f"Empty {name}")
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
    return signed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, help="trusted ROM kernel bundle directory")
    parser.add_argument("vendor", type=Path, help="root of the extracted vendor partition")
    parser.add_argument("--platform-init", required=True, type=Path, help="system/core/rootdir/init.rc")
    args = parser.parse_args()
    report = json.loads(regular(args.bundle, "modules.json").read_text())
    checks = vendor_modules.verify(args.bundle, args.vendor)
    signed = check_signatures(args.bundle, args.vendor, report)
    checks["signed_count"] = len(signed["modules"])
    result = dict(release=report["release"], module_checks=checks,
                  certificate_sha256=signed["cert_sha256"],
                  init_order=init_order(args.vendor, args.platform_init),
                  adsp_runtime_verified=False)
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, ValueError) as error:
        raise SystemExit(str(error)) from error
