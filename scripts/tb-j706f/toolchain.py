#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fetch and verify Android build tools for the TB-J706F kernel."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

AOSP = "https://android.googlesource.com/platform/prebuilts"
TAG = "refs/tags/android-11.0.0_r1"
CLANG = {"a17": "clang-r416183b", "row": "clang-r377782d"}
TOOLS = {
    "clang-r416183b": (
        f"{AOSP}/clang/host/linux-x86/+archive/refs/tags/android-12.0.0_r1/clang-r416183b.tar.gz",
        "0371af7084838ed58c742cbe37dcbbf83a7167b2",
    ),
    "clang-r377782d": (
        f"{AOSP}/clang/host/linux-x86/+archive/{TAG}/clang-r377782d.tar.gz",
        "8c393dc3b47eee3dd54281e7ad741c099df86006",
    ),
    "aarch64-linux-android-4.9": (
        f"{AOSP}/gcc/linux-x86/aarch64/aarch64-linux-android-4.9/+archive/{TAG}.tar.gz",
        "9959a53ab082bef137916638c48c9871c5d82cfd",
    ),
    "arm-linux-androideabi-4.9": (
        f"{AOSP}/gcc/linux-x86/arm/arm-linux-androideabi-4.9/+archive/{TAG}.tar.gz",
        "91c70ff36200356813e0992c39b8b0d47d85aa0b",
    ),
}


def git_tree(directory):
    """Git tree ID, independent of archive timestamps, compression and directory prefix."""
    entries = []
    for path in directory.iterdir():
        name = os.fsencode(path.name)
        if path.is_symlink():
            data = os.readlink(bytes(path))
            mode = b"120000"
        elif path.is_dir():
            entries.append((name + b"/", b"40000 " + name + b"\0" + git_tree(path)))
            continue
        elif path.is_file():
            data = path.read_bytes()
            mode = b"100755" if path.stat().st_mode & 0o100 else b"100644"
        else:
            raise ValueError(f"Unexpected file type: {path}")
        obj = hashlib.sha1(b"blob %d\0" % len(data) + data).digest()
        entries.append((name, mode + b" " + name + b"\0" + obj))
    tree = b"".join(entry for _, entry in sorted(entries))
    return hashlib.sha1(b"tree %d\0" % len(tree) + tree).digest()


def check_tree(path, expected):
    actual = git_tree(path).hex()
    if actual != expected:
        raise ValueError(f"{path}: expected Git tree {expected}, found {actual}")


def extract(cache, name, url, dest, expected):
    archive = cache / (name + ".tar.gz")
    if not archive.exists():
        tmp = archive.with_suffix(".part")
        subprocess.run(["curl", "--proto", "=https", "-fL", "--retry", "3",
                        "--connect-timeout", "30", "-o", tmp, url], check=True)
        tmp.replace(archive)
    dest.mkdir()
    subprocess.run(["tar", "-xzf", archive, "--no-same-owner", "--no-same-permissions",
                    "-C", dest], check=True)
    check_tree(dest, expected)
    print("Verified", name, expected, flush=True)


def prepare(work, profile="a17"):
    root = Path(__file__).resolve().parents[2]
    if work == root or root in work.parents:
        raise ValueError("Select a build directory outside the kernel tree")
    cache = work / "downloads"
    cache.mkdir(parents=True, exist_ok=True)
    tools = work / "tools"
    tools.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=work) as tmp:
        stage = Path(tmp)
        for name, (url, expected) in TOOLS.items():
            if profile != "all" and name in CLANG.values() and name != CLANG[profile]:
                continue
            if (tools / name).exists():
                check_tree(tools / name, expected)
            else:
                extract(cache, name, url, stage / name, expected)
                (stage / name).rename(tools / name)

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="build directory outside the repository")
    parser.add_argument("--profile", choices=(*CLANG, "all"), default="a17",
                        help="Clang 12 (a17, default), Clang 10 (row), or both, plus binutils")
    args = parser.parse_args()
    prepare(args.work.resolve(), args.profile)
