#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the final TB-J706F ARM64 .config against LineageOS FCM 7 offline."""
import argparse
import hashlib
from pathlib import Path
import re
import sys
from xml.etree import ElementTree as ET

# LineageOS/android_kernel_configs at 200b3987b78fc25015bf826b281f0c3851daf146
# kernel_config_t_4.14 uses both files under t/android-4.14.
BASE = "android-base.config"
CONDITIONS = "android-base-conditional.xml"
SHA256 = {
    BASE: "8a16d0ea5ac4d9ac9df4aaf0ac2c1cadfbd6db2fef01bad3b0c2ac18e69de305",
    CONDITIONS: "076b1bf0f6bff22ab73be9a475be4caed3793c719611a29a20be593cfb34f051",
}


def pinned(directory, name):
    data = (directory / name).read_bytes()
    if hashlib.sha256(data).hexdigest() != SHA256[name]:
        raise ValueError(f"Unexpected SHA-256 for {name}")
    return data.decode("utf-8")


def config(text):
    values = {}
    for i, line in enumerate(text.splitlines(), 1):
        disabled = re.fullmatch(r"# (CONFIG_\w+) is not set", line)
        if disabled:
            key, value = disabled[1], "n"
        elif not line.strip() or (line.startswith("#") and not line.startswith("# CONFIG_")):
            continue
        else:
            entry = re.fullmatch(r'(CONFIG_\w+)=([ymn]|-?\d+|0[xX][0-9A-Fa-f]+|"(?:[^"\\]|\\.)*")',
                                 line, re.ASCII)
            if not entry:
                raise ValueError(f"Invalid configuration line {i}")
            key, value = entry.groups()
        if key in values:
            raise ValueError(f"Duplicate {key}")
        values[key] = value
    return values


def check_version(path, release, text, minimum):
    generated = path.parent / "include/config/kernel.release"
    if release is None or generated.exists():
        built = generated.read_text().removesuffix("\n")
        if release is not None and release != built:
            raise ValueError("Explicit release differs from include/config/kernel.release")
        release = built
    match = re.fullmatch(r"(\d+\.\d+)\.(0|[1-9]\d*)(?:\+|[-.+_][\w.+-]+)?", release, re.ASCII)
    family, patch = minimum.rsplit(".", 1)
    if not match or match[1] != family or int(match[2]) < int(patch):
        raise ValueError(f"Expected kernel series {family} with minimum LTS {minimum}")
    header = re.search(r"^# Linux/(\S+) (\S+) Kernel Configuration$", text, re.M)
    if header and (header[1] != "arm64" or header[2] not in (release, match[1] + "." + match[2])):
        raise ValueError("Kernel configuration header differs from ARM64 kernel release")
    print("release", release, "minlts", minimum)


def option(element):
    value = element.find("value")
    if value.get("type") != "bool" or value.text not in ("y", "n"):
        raise ValueError("Unsupported conditional value")
    return element.findtext("key"), value.text


def compare(directory, path, release=None):
    common = config(pinned(directory, BASE))
    # This pinned XML is a fragment containing a kernel followed by groups.
    root = ET.fromstring("<root>" + pinned(directory, CONDITIONS) + "</root>")
    text = path.read_text()
    actual = config(text)
    check_version(path, release, text, root.find("kernel").attrib["minlts"])
    if actual.get("CONFIG_ARM64") != "y":
        raise ValueError("Missing CONFIG_ARM64=y for TB-J706F")
    conditional = {}
    for group in root.findall("group"):
        conditions = dict(map(option, group.findall("conditions/config")))
        # Hidden and disabled booleans can be omitted from a generated .config.
        if not all(actual.get(key, "n") == value for key, value in conditions.items()):
            continue
        for key, value in map(option, group.findall("config")):
            if key in common or key in conditional:
                raise ValueError(f"Duplicate requirement {key}")
            conditional[key] = value

    missing = 0
    for label, required in (("common", common), ("conditional", conditional)):
        diff = [key for key, value in required.items() if actual.get(key, "n") != value]
        print(label, len(required), "diff", len(diff))
        for key in sorted(diff):
            print(key, actual.get(key, "absent"), "->", required[key])
        missing += len(diff)
    return missing


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="pinned t/android-4.14 directory")
    parser.add_argument("config", type=Path, help="final Kbuild .config")
    parser.add_argument("--release", help="required when include/config/kernel.release is absent")
    args = parser.parse_args(argv)
    try:
        return int(compare(args.directory, args.config, args.release) != 0)
    except (ValueError, OSError, ET.ParseError) as error:
        print(f"FCM 7 check failed ({error})", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
