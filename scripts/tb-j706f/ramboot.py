#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare a private S630601 RAM test image with the built-in WLAN profile."""
import argparse
import gzip
import hashlib
import os
import re
from pathlib import Path
import struct
import subprocess

if __package__:
    from . import row
else:
    import row


def image_id(kernel, ramdisk, dtb):
    # Android boot header v2 hashes second and recovery_dtbo even when empty.
    digest = hashlib.sha1()
    for data in (kernel, ramdisk, b"", b"", dtb):
        digest.update(data)
        digest.update(struct.pack("<I", len(data)))
    return digest.digest().ljust(32, b"\0")


def isolate(header, image, speaker):
    """Append only the built-in amplifier's boot-time mute selector."""
    option = b"cirrus_cs35l41.solo"
    if speaker not in (1, 2, 3, 4) or option + b"\0" not in image:
        raise ValueError("Expected an isolation-capable kernel and speaker 1..4")
    cmd = header[64:576].split(b"\0", 1)[0]
    if any(header[64 + len(cmd):576]) or any(header[608:1632]) or option in cmd:
        raise ValueError("Unexpected ROW command line")
    cmd += b" " + option + b"=" + str(speaker).encode("ascii")
    if len(cmd) >= 512:
        raise ValueError("Insufficient command line space")
    header[64:576] = cmd.ljust(512, b"\0")


def pack(stock, image_path, dtb, solo=None):
    row.expect(stock, row.BOOT_HASH, "S630601 boot.img")
    page = struct.unpack_from("<I", stock, 36)[0]
    header = bytearray(stock[:page])
    kernel_size, kernel_addr, ramdisk_size, ramdisk_addr = struct.unpack_from("<4I", header, 8)

    def align(length):
        return (length + page - 1) // page * page

    start = page + align(kernel_size)
    ramdisk = stock[start:start + ramdisk_size]
    row.check_privacy(gzip.decompress(ramdisk), "stock ramdisk")
    kernel = image_path.with_suffix(".gz").read_bytes()
    # Conservatively fit the compressed payload between the two ROW load
    # addresses. Recompress only, leaving the verified kernel and DTs intact.
    if align(len(kernel)) > ramdisk_addr - kernel_addr:
        kernel = subprocess.check_output(["libdeflate-gzip", "-12", "-c", image_path])
    if align(len(kernel)) > ramdisk_addr - kernel_addr:
        raise ValueError("Compressed kernel exceeds ROW kernel-to-ramdisk spacing")
    image = image_path.read_bytes()
    if gzip.decompress(kernel) != image:
        raise ValueError("Recompressed kernel differs from Image")

    if solo is not None:
        isolate(header, image, solo)
    struct.pack_into("<I", header, 8, len(kernel))
    struct.pack_into("<I", header, 1648, len(dtb))
    header[576:608] = image_id(kernel, ramdisk, dtb)
    # No stock RTIC tail, partition padding or AVB footer in a RAM test image.
    return bytes(header) + b"".join(data.ljust(align(len(data)), b"\0")
                                    for data in (kernel, ramdisk, dtb))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="same BUILD_DIR as build.sh --a17")
    parser.add_argument("stock", type=Path, help="unmodified ROW S630601 boot.img")
    parser.add_argument("output", type=Path, help="new file outside the source tree")
    parser.add_argument("--audio", choices=("y", "n"), default="y",
                        help="expect built-in audio (y) or a Phase 1A build (n)")
    parser.add_argument("--amps", choices=("y", "n"),
                        help="expect built-in CS35L41 (defaults to --audio, n for Phase 1B)")
    parser.add_argument("--solo", type=int, choices=(1, 2, 3, 4),
                        help="temporary test, power down all but this protected SPK")
    parser.add_argument("--stage", choices=("row", "net", "core", "fcm7"), default="row")
    parser.add_argument("--cfi-permissive", action="store_true",
                        help="expect an fcm7 diagnostic build with permissive CFI")
    args = parser.parse_args()
    amps = args.amps or args.audio
    if args.solo is not None and amps != "y":
        parser.error("--solo requires built-in amplifiers")
    if amps == "y" and args.audio != "y":
        parser.error("--amps y requires --audio y")
    if row.ROOT in args.output.resolve().parents:
        parser.error("Keep private boot images outside the checkout")
    out = args.build / "out-wlan-builtin"
    release = (out / "include/config/kernel.release").read_text().strip()
    if not re.fullmatch(r"4\.14\.[0-9]+[.-]revanta\.[0-9]{4}\.[0-9]{1,2}\.[0-9]+", release):
        parser.error("Expected a Revanta build")
    config = (out / ".config").read_bytes()
    row.check_profile(config, "row", release)
    row.check_revanta_config(config, "y", args.audio, amps)
    row.a17.verify(out, config, args.stage, True, args.cfi_permissive)
    row.trees(out, False, None, release)
    row.kernel_image(out, config, release, "y", args.audio, amps)
    data = pack(args.stock.read_bytes(), out / "arch/arm64/boot/Image",
                (out / "row-trees/base-trees.bin").read_bytes(), args.solo)
    os.umask(0o077)
    with args.output.open("xb") as f:
        f.write(data)
    print(f"Private RAM boot only, do not flash or distribute. SHA-256 {hashlib.sha256(data).hexdigest()}")


if __name__ == "__main__":
    main()
