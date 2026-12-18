#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and check the Wi-Fi TB-J706F ROW and ZUI kernels and device trees."""
import argparse
import gzip
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
QCOM = ROOT / "arch/arm64/boot/dts/qcom"
INCLUDES = ROOT / "scripts/dtc/include-prefixes"
RELEASE = "4.14.190-perf+"
BOOT_HASH = "26c3943638a48a40de88b7d24faf3dfd94accfacaf66b23858fe0cb7efcb2fda"
DTBO_HASH = "18ae19a59852665e6d26c39cb32a5a55860fc6370ac63c244a818d2373975942"
CONFIG_HASH = "16c97c2fca2d5fc229bb948979487e2488cf06d817494a69fb7d95d4127e384e"
BASE_HASH = "71cf8c641c46fd5f93c5e096f7ccaf65b0470290b178e747c47dcca90968f231"
TABLE_HASH = "9721870dca335e42c93365371e98c54d38dea2dcc0fe9865a09694b79a55c43a"

ZUI_BOOT_HASH = "0e49f53803a899269bc91f8b6894fdf9b6060c9750f6adab00ab4b19a48e7f06"
ZUI_DTBO_HASH = "ca0a401cf258e0a9b7d6895d819605f7855d799c8ee6fd35e970d46236617917"
ZUI_CONFIG_HASH = "3489c76ca332f33ef64b56111bd16fb6457a7c7dafe10d7fbac0e2a58cedb8fb"
ZUI_TABLE_HASH = "541a3d9ebc2e9b951f41afc4b7e40151e36bb97d6ae07cca78cede30b0274560"
ZUI_SELECTOR = b"CONFIG_TB_J706F_ZUI12=y"
ZUI_LOCAL_VALUES = (
    (ZUI_SELECTOR, None),
    (b"CONFIG_USB_CONFIGFS_RNDIS=y", None),
    (b"CONFIG_USB_F_RNDIS=y", None),
    (b"CONFIG_SECURITY_DMESG_RESTRICT=y", None),
    (b"CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE=0x0", b"CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE=0x1"),
    (b"CONFIG_UNMAP_KERNEL_AT_EL0=y", None),
    (b"CONFIG_ARM64_SSBD=y", None),
    (b"CONFIG_INIT_STACK_ALL=y", None),
    (b"CONFIG_REFCOUNT_FULL=y", None),
    (b"CONFIG_SCHED_STACK_END_CHECK=y", None),
    (b"CONFIG_BUG_ON_DATA_CORRUPTION=y", None),
)
ZUI_DISABLED = (
    b"CONFIG_SLAB_MERGE_DEFAULT",
    b"CONFIG_BT_HS",
    b"CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS",
    b"CONFIG_SECURITY_SMACK",
    b"CONFIG_INIT_STACK_NONE",
)
MODULE_ORDER_HASH = "38fd9feac108883be5dfc26c015342d38867be148b55d2d5e32c89addf6bf778"
# Pin the entire resolved optimized configuration, including explicit exclusions.
OPTIMIZED_HASH = "51f75c43cd5ac1f15d104c921ba2dcb644afa3d15f131f3f42e79bcad9e87ba9"
OPTIMIZED_MODULE_ORDER = "18a6dc095db9fdac5a7c93393418068a0511bf64631572d5962c2069ba6e1b3c"

# Preserve the exact entry order of the shipping boot and DTBO containers.
BASES = """
apq8016-sbc apq8096-db820c ipq8074-hk01 msm8916-mtp
msm8992-bullhead-rev-101 msm8994-angler-rev-101 msm8996-mtp
qcs410 qcs610 sa6155 sa6155p sdmmagpie sdmmagpiep sm6150 sm6150p
""".split()

OVERLAYS = """
sm6150-usbc-minidp-idp sm6150-rumi sdmmagpiep-qrd sm6150p-idp
sdmmagpiep-idp sdmmagpie-rumi sdmmagpie-idp sa6155-adp-star
sa6155p-v2-adp-air prairie-iot-idp qcs410-iot sm6150-idp
sm6150-usbc-idp sm6150p-qrd sa6155p-adp-air sdmmagpiep-atp
qcs610-iot sa6155p-v2-adp-star sdmmagpie-external-codec-idp sa6155-adp-air
sdmmagpie-qrd qcs610-ipc sdmmagpie-dual-display-idp sm6150-external-codec-idp
sdmmagpie-atp prairie-iot-usbc-minidp-idp sdmmagpie-usbc-idp sm6150-qrd
prairie-iot-external-codec-idp sa6155p-adp-star sm6150-cmd-mode-display-idp
prairie-iot-usbc-idp
""".split()


# The PRC bootloader uses a different index for every entry, even shared ones.
ZUI_OVERLAYS = """
sm6150p-qrd prairie-iot-external-codec-idp sa6155p-adp-air
sm6150-usbc-minidp-idp sdmmagpie-external-codec-idp prairie-iot-usbc-minidp-idp
sm6150-qrd sdmmagpie-rumi sdmmagpiep-qrd
sdmmagpie-atp qcs610-ipc sdmmagpie-usbc-idp
sdmmagpie-dual-display-idp sdmmagpiep-idp sa6155-adp-air
prairie-iot-usbc-idp sdmmagpiep-atp qcs410-iot
sm6150-external-codec-idp sdmmagpie-idp prairie-iot-idp
sm6150-rumi sa6155p-v2-adp-star sm6150-idp
sdmmagpie-qrd sm6150-usbc-idp sm6150-cmd-mode-display-idp
qcs610-iot sm6150p-idp sa6155p-v2-adp-air
sa6155-adp-star sa6155p-adp-star
""".split()


def expect(data, digest, label):
    if sha256(data).hexdigest() != digest:
        raise ValueError(f"{label} differs from the selected firmware")


def config_of(image):
    start = image.index(b"IKCFG_ST") + 8
    return gzip.decompress(image[start:image.index(b"IKCFG_ED", start)])


def config_values(data):
    return sorted(line for line in data.splitlines() if line.startswith(b"CONFIG_"))


def check_config(data, zui12=False, built=False, optimized=False):
    values = config_values(data)
    if optimized:
        if not (zui12 and built):
            raise ValueError("Optimization is only valid for a rebuilt ZUI image")
        expect(data, OPTIMIZED_HASH, "optimized configuration")
        print(f"Verified optimized profile with {len(values)} assigned Kconfig values")
        return
    if zui12 and built:
        # Require each deliberate change before comparing the stock digest.
        lines = data.splitlines()
        for local, stock in ZUI_LOCAL_VALUES:
            key = local.split(b"=", 1)[0] + b"="
            if ([v for v in values if v.startswith(key)] != [local]
                    or b"# " + key[:-1] + b" is not set" in lines):
                raise ValueError(f"Expected exactly one {local.decode()}")
            values.remove(local)
            if stock is not None:
                values.append(stock)
        for key in ZUI_DISABLED:
            if (lines.count(b"# " + key + b" is not set") != 1
                    or any(v.startswith(key + b"=") for v in values)):
                raise ValueError(f"Expected disabled {key.decode()}")
            values.append(key + b"=y")
        values.sort()
    expect(b"\n".join(values), ZUI_CONFIG_HASH if zui12 else CONFIG_HASH,
           "kernel configuration")
    if zui12 and built:
        print(f"Verified {len(ZUI_LOCAL_VALUES)} ZUI settings and {len(ZUI_DISABLED)} disabled options")
        print(f"Verified {len(values)} stock values after accounting for local changes")
    else:
        print(f"Matched {len(values)} assigned Kconfig values")


def references(archive, zui12=False):
    if zui12:
        directory = Path(archive)
        boot = (directory / "boot.img").read_bytes()
        dtbo = (directory / "dtbo.img").read_bytes()
        expect(boot, ZUI_BOOT_HASH, "ZUI boot.img")
        expect(dtbo, ZUI_DTBO_HASH, "ZUI dtbo.img")
    else:
        with zipfile.ZipFile(archive) as z:
            boot = z.read("TB-J706F_S630601_230828_ROW_SVC/image/boot.img")
            dtbo = z.read("TB-J706F_S630601_230828_ROW_SVC/image/dtbo.img")
        expect(boot, BOOT_HASH, "ROW boot.img")
        expect(dtbo, DTBO_HASH, "ROW dtbo.img")
    # Known v2 image, with no second stage or recovery DTBO.
    kernel, ramdisk = struct.unpack_from("<I4xI", boot, 8)
    page = struct.unpack_from("<I", boot, 36)[0]
    off = page + sum((n + page - 1) // page * page for n in (kernel, ramdisk))
    length = struct.unpack_from("<I", boot, 1648)[0]
    config = config_of(zlib.decompress(boot[page:page + kernel], wbits=31))
    check_config(config, zui12)
    return config, boot[off:off + length], dtbo


def compile_dts(stem, output, zui12=False):
    data = subprocess.check_output([
        "clang.real", "-E", "-nostdinc", "-I", INCLUDES, "-undef",
        "-D__DTS__", "-DTB_J706F_ZUI12" if zui12 else "-DTB_J706F_S630601",
        "-x", "assembler-with-cpp",
        QCOM / (stem + ".dts"),
    ])
    subprocess.run(["dtc", "-q", "-@", "-H", "epapr", "-b", "0",
                    "-i", QCOM, "-i", INCLUDES, "-o", output, "-"],
                   input=data, check=True)


def overlay_table(blobs):
    # Android DT table version 0, with empty id, rev and custom fields.
    offset = 32 + 32 * len(blobs)
    entries = bytearray()
    for blob in blobs:
        entries += struct.pack(">8I", len(blob), offset, 0, 0, 0, 0, 0, 0)
        offset += len(blob)
    header = struct.pack(">8I", 0xd7b7ab1e, offset, 32, 32, len(blobs), 32, 4096, 0)
    return header + entries + b"".join(blobs)


def trees(out, rebuild, reference, zui12=False):
    directory = out / ("zui12-trees" if zui12 else "row-trees")
    entries = ZUI_OVERLAYS if zui12 else OVERLAYS
    directory.mkdir(exist_ok=True)
    bases = []
    overlays = []
    for names, suffix, blobs in [(BASES, ".dtb", bases), (entries, ".dtbo", overlays)]:
        for name in names:
            stem = name if suffix == ".dtb" else name + "-overlay"
            path = directory / (stem + suffix)
            if rebuild:
                compile_dts(stem, path, zui12)
            blobs.append(path.read_bytes())
    base = b"".join(bases)
    table = overlay_table(overlays)
    expect(base, BASE_HASH, "base trees")
    expect(table, ZUI_TABLE_HASH if zui12 else TABLE_HASH, "overlay table")
    if reference:
        _, stock, dtbo = reference
        # The last FDT is kernel-specific RTIC data. Never copy it to another kernel.
        if stock[:len(base)] != base or stock[len(base):len(base)+4] != b"\xd0\x0d\xfe\xed":
            raise ValueError("boot.img base tree mismatch")
        if dtbo[:len(table)] != table:
            raise ValueError("dtbo.img table mismatch")
    for name in ("sdmmagpie", "sdmmagpiep"):
        primary = out / "arch/arm64/boot/dts/qcom" / (name + ".dtb")
        if primary.read_bytes() != bases[BASES.index(name)]:
            raise ValueError(f"Kbuild output differs for {name}")
    print(f"Matched {len(bases)} base DTBs and {len(overlays)} DTBO entries including table order")
    # Raw comparison payloads only, without RTIC, partition padding or AVB.
    for name, content in [("base-trees.bin", base), ("overlay-table.bin", table)]:
        path = directory / name
        if rebuild:
            path.write_bytes(content)
        elif path.read_bytes() != content:
            raise ValueError(f"Stale {name}")


def kernel_image(out, config, optimized=False):
    boot = out / "arch/arm64/boot"
    image = gzip.decompress((boot / "Image.gz").read_bytes())
    if image != (boot / "Image").read_bytes() or image[56:60] != b"ARM\x64":
        raise ValueError("Expected matching compressed and raw ARM64 images")
    if b"Linux version " + RELEASE.encode() + b" " not in image or config_of(image) != config:
        raise ValueError("Unexpected kernel release or embedded configuration")
    order = (out / "modules.order").read_bytes()
    expect(order, OPTIMIZED_MODULE_ORDER if optimized else MODULE_ORDER_HASH,
           "in-tree module list")
    modules = order.decode("ascii").splitlines()
    if not modules or not (out / "Module.symvers").stat().st_size:
        raise ValueError("Missing module build output")
    for item in modules:
        path = out / item.removeprefix("kernel/")
        if not path.is_file() or b"vermagic=" + RELEASE.encode() + b" " not in path.read_bytes():
            raise ValueError(f"Missing or incompatible module: {item}")
    print(f"Verified ARM64 {RELEASE}, embedded config and {len(modules)} in-tree modules")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["trees", "verify", "extract"])
    parser.add_argument("out", type=Path)
    parser.add_argument("--stock", type=Path, help="ROW ZIP or ZUI boot.img/dtbo.img directory")
    parser.add_argument("--zui12", action="store_true", help="PRC ZUI 14.0.280")
    parser.add_argument("--optimized", action="store_true", help="Optimized PRC build")
    args = parser.parse_args()
    if args.optimized and (not args.zui12 or args.action == "extract"):
        parser.error("--optimized requires --zui12 and a built tree")
    out = args.out.resolve()
    if out == ROOT or ROOT in out.parents:
        parser.error("Use an output directory outside the kernel checkout")
    reference = references(args.stock, args.zui12) if args.stock else None
    if args.action == "extract":
        if not reference:
            parser.error("extract requires --stock")
        out.mkdir(parents=True, exist_ok=True)
        (out / "stock.config").write_bytes(reference[0])
        return
    config = (out / ".config").read_bytes()
    check_config(config, args.zui12, built=True, optimized=args.optimized)
    trees(out, args.action == "trees", reference, args.zui12)
    if args.action == "verify":
        kernel_image(out, config, optimized=args.optimized)


if __name__ == "__main__":
    main()
