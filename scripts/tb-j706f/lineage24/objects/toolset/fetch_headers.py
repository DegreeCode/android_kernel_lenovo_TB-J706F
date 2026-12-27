#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Materialize only the locked Android UAPI and AID text headers."""
import hashlib
import re
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
SOURCES = {
    "sdk/bionic/": ("android_bionic", "ff3bb041547924ac1a7504e4b3bd3ea18169ca2f"),
    "sdk/system/core/": ("android_system_core", "65d661b1a536701e8b118be4e9728d7b5ca727c9"),
}
LINK = "sdk/system/core/libcutils/include/cutils/android_filesystem_config.h"
TARGET = "../private/android_filesystem_config.h"


def fetch(line):
    digest, rel = line.split("  ", 1)
    if not (re.fullmatch("[0-9a-f]{64}", digest) and rel.endswith(".h")
            and ".." not in Path(rel).parts):
        raise ValueError(f"Invalid header manifest entry {rel}")
    p = HERE / rel
    if p.exists():
        if hashlib.sha256(p.read_bytes()).hexdigest() != digest:
            raise ValueError(f"Existing header does not match {rel}")
        return
    p.parent.mkdir(parents=True, exist_ok=True)
    if rel == LINK:
        if p.is_symlink() and p.readlink() != Path(TARGET):
            raise ValueError("Unexpected cutils symlink")
        if not p.is_symlink():
            p.symlink_to(TARGET)
        return
    prefix, (repo, rev) = next(pair for pair in SOURCES.items() if rel.startswith(pair[0]))
    url = "https://raw.githubusercontent.com/LineageOS/{}/{}/{}".format(repo, rev, rel[len(prefix):])
    with urlopen(url, timeout=60) as response:
        raw = response.read()
    if hashlib.sha256(raw).hexdigest() != digest:
        raise ValueError(f"Header digest mismatch for {rel}")
    with p.open("xb") as out:
        out.write(raw)


def main():
    lines = (HERE / "sdk.sha256").read_text().splitlines()
    with ThreadPoolExecutor(max_workers=6) as pool:
        list(pool.map(fetch, lines))
    for line in lines:
        digest, rel = line.split("  ", 1)
        if hashlib.sha256((HERE / rel).read_bytes()).hexdigest() != digest:
            raise ValueError(f"Failed to materialize {rel}")
    print(f"Verified {len(lines)} Android headers including the libcutils link")


if __name__ == "__main__":
    main()
