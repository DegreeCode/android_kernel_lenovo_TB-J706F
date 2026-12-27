#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and check the Wi-Fi TB-J706F S630601 ROW and Revanta kernels and trees."""
import argparse
import gzip
from hashlib import sha256
from pathlib import Path
import re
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
PEARL_BASE_HASHES = {
    "sdmmagpie": "63bcc5b58c1ce4f4cc30dfa49a8159468a43ce09690715a730ccda27df0cdc90",
    "sdmmagpiep": "c1744f674939b5bd50de0204750e07fa315eb1948ddbd3808b2ab27112ca9f98",
    "sm6150": "0c0b0e704fd34655e701ed448811f4f41a737585afd265ce4fc2be7a05b8a1c4",
    "sm6150p": "a25ef4623947a8da8dffba9de1a1a5a43174899ae018a6e7431d4f7cb6a613d6",
}

MODULE_ORDER_HASH = "38fd9feac108883be5dfc26c015342d38867be148b55d2d5e32c89addf6bf778"
REVANTA_MODULES = {
    "drivers/char/rdbg.ko",
    "drivers/media/platform/msm/dvb/adapter/mpq-adapter.ko",
    "drivers/media/platform/msm/dvb/demux/mpq-dmx-hw-plugin.ko",
    "drivers/media/rc/msm-geni-ir.ko",
    "drivers/media/usb/gspca/gspca_main.ko",
    "drivers/mmc/core/mmc_test.ko",
    "drivers/net/wireless/ath/wil6210/wil6210.ko",
    "drivers/platform/msm/msm_11ad/msm_11ad_proxy.ko",
    "drivers/soc/qcom/llcc_perfmon.ko",
    "drivers/video/backlight/lcd.ko",
    "net/bridge/br_netfilter.ko",
}
WLAN_MODULE = "drivers/staging/qcacld-3.0/wlan.ko"
WLAN_VERSION = b"5.2.022.12B"
WLAN_DEPS = ("CFG80211", "WLAN", "ICNSS", "ICNSS_QMI", "CLD_LL_CORE",
             "CNSS_GENL", "WCNSS_MEM_PRE_ALLOC")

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


def expect(data, digest, label):
    if sha256(data).hexdigest() != digest:
        raise ValueError(f"{label} differs from S630601")


def config_of(image):
    try:
        start = image.index(b"IKCFG_ST") + 8
        end = image.index(b"IKCFG_ED", start)
    except ValueError as exc:
        raise ValueError("Missing embedded kernel configuration markers") from exc
    return gzip.decompress(image[start:end])


def config_values(data):
    return sorted(line for line in data.splitlines() if line.startswith(b"CONFIG_"))


def check_config(data):
    values = config_values(data)
    expect(b"\n".join(values), CONFIG_HASH, "kernel configuration")
    print(f"Matched {len(values)} assigned Kconfig values")


def check_privacy(data, label):
    if b"/home/" in data or b"/Users/" in data:
        raise ValueError(f"Home directory in {label}")


def check_revanta_config(data, wlan="n"):
    check_privacy(data, ".config")
    values = set(data.splitlines())
    for option in ("CC_STACKPROTECTOR_STRONG", "HARDENED_USERCOPY", "RANDOMIZE_BASE",
                   "SLAB_FREELIST_HARDENED", "SLAB_FREELIST_RANDOM", "STRICT_KERNEL_RWX",
                   "BPF_JIT_ALWAYS_ON", "REFCOUNT_FULL", "SECURITY_DMESG_RESTRICT",
                   "SECURITY_PERF_EVENTS_RESTRICT"):
        if f"CONFIG_{option}=y".encode() not in values:
            raise ValueError(f"Revanta requires CONFIG_{option}=y")
    for option in ("DEVMEM", "PROC_KCORE", "TOUCHSCREEN_HIMAX_CHIPSET"):
        if f"CONFIG_{option}=y".encode() in values:
            raise ValueError(f"Unexpected CONFIG_{option}=y")
    # The original Revanta config predates the QCA_CLD_WLAN symbol.
    modes = [line for line in data.splitlines() if line.startswith(b"CONFIG_QCA_CLD_WLAN=")]
    if modes != ([] if wlan == "n" else [f"CONFIG_QCA_CLD_WLAN={wlan}".encode()]):
        raise ValueError(f"Expected CONFIG_QCA_CLD_WLAN={wlan}")
    if (b"CONFIG_QCA_CLD_WLAN_AUTOSTART=y" in values) != (wlan == "y"):
        raise ValueError("Unexpected CONFIG_QCA_CLD_WLAN_AUTOSTART setting")
    if wlan != "n":
        if b'CONFIG_QCA_CLD_WLAN_PROFILE="default"' not in values:
            raise ValueError("Expected default WLAN profile")
        for option in WLAN_DEPS:
            if f"CONFIG_{option}=y".encode() not in values:
                raise ValueError(f"WLAN requires CONFIG_{option}=y")


def references(archive):
    with zipfile.ZipFile(archive) as z:
        boot = z.read("TB-J706F_S630601_230828_ROW_SVC/image/boot.img")
        dtbo = z.read("TB-J706F_S630601_230828_ROW_SVC/image/dtbo.img")
    expect(boot, BOOT_HASH, "boot.img")
    expect(dtbo, DTBO_HASH, "dtbo.img")
    # Known v2 image, with no second stage or recovery DTBO.
    kernel, ramdisk = struct.unpack_from("<I4xI", boot, 8)
    page = struct.unpack_from("<I", boot, 36)[0]
    off = page + sum((n + page - 1) // page * page for n in (kernel, ramdisk))
    length = struct.unpack_from("<I", boot, 1648)[0]
    config = config_of(zlib.decompress(boot[page:page + kernel], wbits=31))
    check_config(config)
    return config, boot[off:off + length], dtbo


def compile_dts(stem, output):
    data = subprocess.check_output([
        "clang.real", "-E", "-nostdinc", "-I", INCLUDES, "-undef",
        "-D__DTS__", "-DTB_J706F_S630601", "-x", "assembler-with-cpp",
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


def trees(out, rebuild, reference, revanta=None):
    directory = out / "row-trees"
    directory.mkdir(exist_ok=True)
    bases = []
    overlays = []
    for names, suffix, blobs in [(BASES, ".dtb", bases), (OVERLAYS, ".dtbo", overlays)]:
        for name in names:
            stem = name if suffix == ".dtb" else name + "-overlay"
            path = directory / (stem + suffix)
            if rebuild:
                compile_dts(stem, path)
            blobs.append(path.read_bytes())
    base = b"".join(bases)
    table = overlay_table(overlays)
    if revanta is None:
        expect(base, BASE_HASH, "base trees")
    else:
        for name, digest in PEARL_BASE_HASHES.items():
            expect(bases[BASES.index(name)], digest, f"{name}.dtb")
    expect(table, TABLE_HASH, "overlay table")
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


def check_revanta_modules(out, modules, image, wlan):
    expected = REVANTA_MODULES | ({WLAN_MODULE} if wlan == "m" else set())
    actual = set(modules)
    if len(modules) != len(actual):
        raise ValueError("Duplicate module in modules.order")
    if actual != expected:
        raise ValueError(f"Missing modules {sorted(expected - actual)}, "
                         f"unexpected modules {sorted(actual - expected)}")
    if (WLAN_VERSION in image) != (wlan == "y"):
        raise ValueError(f"Unexpected WLAN driver version or placement in Image for WLAN={wlan}")
    if wlan == "y":
        symbols = (out / "System.map").read_bytes()
        # This profile uses non-LTO initcall names from include/linux/init.h.
        calls = re.findall(rb"^\w+ \w __initcall_hdd_module_init(\w+)$", symbols, re.M)
        if calls != [b"7"] or not re.search(rb"^\w+ [tT] hdd_module_init$", symbols, re.M):
            raise ValueError("Expected one built-in WLAN late initcall symbol in System.map")
    if wlan != "m" and (out / WLAN_MODULE).exists():
        raise ValueError("Stale wlan.ko in non-module build")


def kernel_image(out, config, revanta=None, wlan="n"):
    release = revanta if revanta is not None else RELEASE
    boot = out / "arch/arm64/boot"
    image = gzip.decompress((boot / "Image.gz").read_bytes())
    if image != (boot / "Image").read_bytes() or image[56:60] != b"ARM\x64":
        raise ValueError("Expected matching compressed and raw ARM64 images")
    banner = b"Linux version " + release.encode() + b" "
    if banner not in image:
        raise ValueError(f"Expected Linux version {release}")
    if revanta is not None:
        # The banner can occur more than once in the image.
        for match in re.finditer(re.escape(banner) + rb"[^\0\n]*", image):
            check_privacy(match.group(), "kernel banner")
    if config_of(image) != config:
        raise ValueError("Embedded configuration differs from .config")
    order = (out / "modules.order").read_bytes()
    if revanta is None:
        expect(order, MODULE_ORDER_HASH, "in-tree module list")
    modules = [item.removeprefix("kernel/") for item in order.decode("ascii").splitlines()]
    if not modules or (revanta is None and not (out / "Module.symvers").stat().st_size):
        raise ValueError("Missing module build output")
    if revanta is not None:
        check_revanta_modules(out, modules, image, wlan)
    vermagic = b"vermagic=" + release.encode() + b" "
    for item in modules:
        path = Path(item)
        if path.is_absolute() or ".." in path.parts or path.suffix != ".ko":
            raise ValueError(f"Invalid module path: {item}")
        path = out / path
        data = path.read_bytes() if path.is_file() else b""
        if vermagic not in data:
            raise ValueError(f"Missing or incompatible module: {item}")
        if item == WLAN_MODULE:
            if WLAN_VERSION not in data or b"\0name=wlan\0" not in data:
                raise ValueError("Unexpected WLAN driver version or module name in wlan.ko")
    print(f"Verified ARM64 {release}, embedded config and {len(modules)} in-tree modules")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["trees", "verify", "extract"])
    parser.add_argument("out", type=Path)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--stock", type=Path, help="S630601 ROW service ZIP")
    source.add_argument("--revanta", metavar="RELEASE", help="expected Revanta kernel release")
    parser.add_argument("--wlan", choices=("y", "m", "n"),
                        help="expected Revanta WLAN build mode (default n)")
    args = parser.parse_args()
    if args.wlan is not None and args.revanta is None:
        parser.error("--wlan requires --revanta")
    wlan = args.wlan or "n"
    out = args.out.resolve()
    if out == ROOT or ROOT in out.parents:
        parser.error("Use an output directory outside the kernel checkout")
    reference = references(args.stock) if args.stock else None
    if args.action == "extract":
        if not reference:
            parser.error("extract requires --stock")
        out.mkdir(parents=True, exist_ok=True)
        (out / "stock.config").write_bytes(reference[0])
        return
    config = (out / ".config").read_bytes()
    if args.revanta is None:
        check_config(config)
    else:
        check_revanta_config(config, wlan)
    trees(out, args.action == "trees", reference, args.revanta)
    if args.action == "verify":
        kernel_image(out, config, args.revanta, wlan)


if __name__ == "__main__":
    main()
