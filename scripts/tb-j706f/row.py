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

if __package__:
    from . import a17
else:
    import a17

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
KHEADERS_MODULE = "kernel/kheaders.ko"
# Composite objects in techpack/audio/Kbuild initialization order.
AUDIO_ORDER = tuple(f"techpack/audio/{name}_dlkm.ko" for name in """
wglink q6_pdr q6_notifier snd_event apr adsp_loader q6 usf pinctrl_wcd
pinctrl_lpi swr swr_ctrl platform native hdmi wcd_spi stub wcd_core
wcd9xxx wsa881x mbhc wcd934x bolero_cdc wsa_macro va_macro rx_macro
tx_macro wcd937x wcd937x_slave machine
""".split())
AUDIO_MODULES = frozenset(AUDIO_ORDER)
AUDIO_DEPS = ("ARCH_SM6150", "ARCH_SDMMAGPIE", "SND_SOC", "SLIMBUS", "ION",
              "MSM_ADSPRPC", "MSM_PIL",
              "MSM_PIL_SSR_GENERIC", "MSM_SUBSYSTEM_RESTART", "MSM_SERVICE_LOCATOR",
              "MSM_SERVICE_NOTIFIER", "RPMSG_QCOM_GLINK_SMEM", "QCOM_QMI_HELPERS",
              "SND_SOC_AC108", "SND_SOC_DBMDX")
# Set up the PDR notifier chain at subsys init, register clients at device
# init and only then issue the asynchronous service lookup at late init.
AUDIO_INIT = (("audio_pdr_subsys_init", 4), ("audio_notifier_init", 6),
              ("apr_driver_init", 6), ("adsp_loader_init", 6), ("audio_q6_init", 6),
              ("sm6150_asoc_machine_driver_init", 6), ("audio_pdr_late_init", 7))
AMP_ORDER = ("sound/soc/codecs/cs35l41/cirrus_wm_adsp.ko",
             "sound/soc/codecs/cs35l41/cirrus_cs35l41.ko")
AMP_MODULES = frozenset(AMP_ORDER)
MODULAR_MODULES = frozenset(REVANTA_MODULES) | AUDIO_MODULES | AMP_MODULES | {WLAN_MODULE}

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


# Android 12 ZUI 14.0.280 uses a distinct DT table order. Its four Pearl
# base DTBs match the ROW hashes above. Never include the stock RTIC tail.
REVANTA_BASE_HASH = "a50375fd4fd8f427e35e35cf5b89b508439e121be4aaf258d07b64db229fef4e"
# Both Revanta profiles include the physical dimensions of the Pearl panels.
REVANTA_TABLE_HASH = "0f325d72dc219f6fc3901b232bf95b83f9c804209b994ba1dc76aa6183d002d3"
ZUI12_TABLE_HASH = "d581785cee0d52e516eab5e8b2eabdc236bad417799ae49466ee1d3410f98743"
ZUI12_OVERLAYS = """
sm6150p-qrd prairie-iot-external-codec-idp sa6155p-adp-air sm6150-usbc-minidp-idp
sdmmagpie-external-codec-idp prairie-iot-usbc-minidp-idp sm6150-qrd sdmmagpie-rumi
sdmmagpiep-qrd sdmmagpie-atp qcs610-ipc sdmmagpie-usbc-idp sdmmagpie-dual-display-idp
sdmmagpiep-idp sa6155-adp-air prairie-iot-usbc-idp sdmmagpiep-atp qcs410-iot
sm6150-external-codec-idp sdmmagpie-idp prairie-iot-idp sm6150-rumi
sa6155p-v2-adp-star sm6150-idp sdmmagpie-qrd sm6150-usbc-idp
sm6150-cmd-mode-display-idp qcs610-iot sm6150p-idp sa6155p-v2-adp-air sa6155-adp-star
sa6155p-adp-star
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


def check_revanta_config(data, wlan="n", audio="n", amps="n"):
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
    if amps != "n" and amps != audio:
        raise ValueError("Amplifier mode must match the SM6150 audio profile")
    # Older profiles predate the respective driver symbols.
    for option, mode in (("QCA_CLD_WLAN", wlan), ("TB_J706F_AUDIO", audio),
                         ("SND_SOC_CS35L41", amps), ("SND_SOC_CS35L41_I2C", amps)):
        prefix = f"CONFIG_{option}=".encode()
        modes = [line for line in data.splitlines() if line.startswith(prefix)]
        if modes != [prefix + mode.encode()] and not (mode == "n" and not modes):
            raise ValueError(f"Expected CONFIG_{option}={mode}")
    if (b"CONFIG_QCA_CLD_WLAN_AUTOSTART=y" in values) != (wlan == "y"):
        raise ValueError("Unexpected CONFIG_QCA_CLD_WLAN_AUTOSTART setting")
    if wlan != "n":
        if b'CONFIG_QCA_CLD_WLAN_PROFILE="default"' not in values:
            raise ValueError("Expected default WLAN profile")
        for option in WLAN_DEPS:
            if f"CONFIG_{option}=y".encode() not in values:
                raise ValueError(f"WLAN requires CONFIG_{option}=y")
    if audio != "n":
        for option in AUDIO_DEPS:
            if f"CONFIG_{option}=y".encode() not in values:
                raise ValueError(f"Audio requires CONFIG_{option}=y")
        # Keep the header archive outside the built-in RAM test kernel.
        headers = "m" if audio == "y" else "y"
        if f"CONFIG_IKHEADERS={headers}".encode() not in values:
            raise ValueError(f"Audio profile requires CONFIG_IKHEADERS={headers}")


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


def compile_dts(stem, output, profile="row", *, stock=False):
    data = subprocess.check_output([
        "clang.real", "-E", "-nostdinc", "-I", INCLUDES, "-undef",
        "-D__DTS__", "-DTB_J706F_S630601",
        *(["-DTB_J706F_STOCK_DT"] if stock else []),
        *(["-DTB_J706F_ZUI12"] if profile == "zui12" else []),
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


def check_profile(config, profile, release):
    zui = profile == "zui12"
    if profile not in ("row", "zui12") or zui != (b"CONFIG_TB_J706F_ZUI12=y" in config.splitlines()):
        raise ValueError("DT profile differs from kernel configuration")
    if zui != bool(release and release.endswith("-zui12")):
        raise ValueError("DT profile differs from kernel release")


def trees(out, rebuild, reference, revanta=None, profile="row"):
    if profile not in ("row", "zui12") or (profile == "zui12" and (reference or not revanta)):
        raise ValueError("Invalid DT reference profile")
    order = ZUI12_OVERLAYS if profile == "zui12" else OVERLAYS
    directory = out / (profile + "-trees")
    directory.mkdir(exist_ok=True)
    bases = []
    overlays = []
    for names, suffix, blobs in [(BASES, ".dtb", bases), (order, ".dtbo", overlays)]:
        for name in names:
            stem = name if suffix == ".dtb" else name + "-overlay"
            path = directory / (stem + suffix)
            if rebuild:
                compile_dts(stem, path, profile, stock=revanta is None)
            blobs.append(path.read_bytes())
    base = b"".join(bases)
    table = overlay_table(overlays)
    if revanta is None:
        expect(base, BASE_HASH, "base trees")
        table_hash = TABLE_HASH
    else:
        table_hash = ZUI12_TABLE_HASH if profile == "zui12" else REVANTA_TABLE_HASH
        if sha256(base).hexdigest() != REVANTA_BASE_HASH:
            raise ValueError("Revanta base tree contents or order differ")
        for name, digest in PEARL_BASE_HASHES.items():
            expect(bases[BASES.index(name)], digest, f"{name}.dtb")
    # The table hash binds every header, entry, overlay and position.
    if sha256(table).hexdigest() != table_hash:
        raise ValueError(f"Unexpected {profile} overlay table or entry order")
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


# Clang LTO embeds the per-unit counter and source line in init.h, then
# gives local symbols optional CFI or ThinLTO suffixes. Match complete names.
LTO_SUFFIX = rb"(?:\$[0-9a-f]{32})?(?:\.cfi|\.llvm\.[0-9]+)*$"


def linked_function(symbols, name):
    return re.search(rb"^[0-9a-fA-F]+ [tT] " + re.escape(name) + LTO_SUFFIX, symbols, re.M)


def initcall_address(symbols, function, level, label):
    name = function.encode()
    calls = re.findall(rb"^([0-9a-fA-F]+) \w __initcall_(?:[0-9]+_[0-9]+_)?" +
                       re.escape(name) + rb"(\w+)" + LTO_SUFFIX, symbols, re.M)
    if (len(calls) != 1 or calls[0][1] != str(level).encode() or
            not linked_function(symbols, name)):
        raise ValueError(f"Expected one built-in {label} initcall symbol at level {level} for {function}")
    return int(calls[0][0], 16)


def check_audio_init(symbols, amps="n"):
    # Compare linked initcall addresses, not object list or function addresses.
    addresses = {name: initcall_address(symbols, name, level, "audio") for name, level in AUDIO_INIT}
    if list(addresses.values()) != sorted(set(addresses.values())):
        raise ValueError("Unexpected built-in audio initcall order")
    if amps == "y":
        amp = initcall_address(symbols, "cs35l41_i2c_driver_init", 6, "audio")
        if amp >= addresses["sm6150_asoc_machine_driver_init"] or amp in addresses.values():
            raise ValueError("Expected CS35L41 initcall before the SM6150 machine")
        if not linked_function(symbols, b"wm_adsp_protection_check"):
            raise ValueError("Missing built-in wm_adsp_protection_check")


def check_revanta_modules(out, modules, image, wlan, audio="n", amps="n"):
    expected = REVANTA_MODULES | ({WLAN_MODULE} if wlan == "m" else set())
    if audio == "y":
        expected.add(KHEADERS_MODULE)
    elif audio == "m":
        expected.update(AUDIO_MODULES)
    if amps == "m":
        expected.update(AMP_MODULES)
    actual = set(modules)
    if len(modules) != len(actual):
        raise ValueError("Duplicate module in modules.order")
    if actual != expected:
        raise ValueError(f"Missing modules {sorted(expected - actual)}, "
                         f"unexpected modules {sorted(actual - expected)}")
    if (WLAN_VERSION in image) != (wlan == "y"):
        raise ValueError(f"Unexpected WLAN driver version or placement in Image for WLAN={wlan}")
    if wlan == "y" or audio == "y":
        symbols = (out / "System.map").read_bytes()
    if audio == "y":
        check_audio_init(symbols, amps)
        if any((out / module).exists() for module in AMP_MODULES):
            raise ValueError("Stale Cirrus module in built-in audio build")
    if wlan == "y":
        initcall_address(symbols, "hdd_module_init", 7, "WLAN")
    if wlan != "m" and (out / WLAN_MODULE).exists():
        raise ValueError("Stale wlan.ko in non-module build")


def check_arm64_prologue_safety(image: bytes):
    """Reject Clang 10 prologues that touch the frame before reserving it."""
    mov_fp_sp = struct.pack("<I", 0x910003FD)
    count = 0
    first = []
    # Find candidates in C rather than decoding every word of a large Image.
    start = image.find(mov_fp_sp)
    while start != -1:
        if start % 4:
            start = image.find(mov_fp_sp, start + 1)
            continue
        accessed = False
        # The access must be within 17 instructions. If it is the 17th,
        # still check for a subsequent allocation in the same basic block.
        for pos in range(start + 4, len(image) - 3, 4):
            if not accessed and pos > start + 17 * 4:
                break
            word, = struct.unpack_from("<I", image, pos)
            if word == 0x910003FD:
                break
            # B/BL, B.cond, CBZ/CBNZ, TBZ/TBNZ, register branches and RET.
            if (word & 0x7C000000 == 0x14000000 or word & 0xFF000000 == 0x54000000 or
                    word & 0x7C000000 == 0x34000000 or word & 0xFE000000 == 0xD6000000):
                break
            # SUB SP, SP with an immediate or extended register, or a negative
            # pre-indexed STR[B/H]/STP with writeback to SP.
            if ((word & 0xFF8003FF == 0xD10003FF and word & 0x003FFC00) or
                    word & 0xFFE003FF == 0xCB2003FF or
                    word & 0x3FF00FE0 == 0x38100FE0 or
                    word & 0x3BE003E0 == 0x29A003E0):
                if accessed:
                    count += 1
                    if len(first) < 5:
                        first.append(hex(start))
                break
            # STUR/LDUR (imm9 sign bit 20) or signed-offset STP/LDP
            # (imm7 sign bit 21). Both must use x29 without writeback.
            # Include LDURSB/LDURSH to W or X and LDURSW, excluding PRFUM.
            if (word & 0x3FB00FE0 == 0x381003A0 or
                    word & 0xBFB00FE0 == 0x389003A0 or
                    word & 0xFFF00FE0 == 0xB89003A0 or
                    word & 0x3BA003E0 == 0x292003A0):
                accessed = True
        start = image.find(mov_fp_sp, start + 4)
    if count:
        raise ValueError(f"{count} unsafe ARM64 below-SP prologues at Image offsets "
                         + ", ".join(first))


MODULE_SIGNATURE = b"~Module signature appended~\n"


def check_installed_modules(out, release, modules):
    root = out / "modinst/lib/modules" / release / "kernel"
    installed = {path.relative_to(root).as_posix() for path in root.rglob("*.ko")}
    if installed != set(modules):
        raise ValueError(f"Missing installed modules {sorted(set(modules) - installed)}, "
                         f"unexpected installed modules {sorted(installed - set(modules))}")
    vermagic = b"vermagic=" + release.encode() + b" "
    for name in modules:
        data = (root / name).read_bytes()
        if vermagic not in data or not data.endswith(MODULE_SIGNATURE):
            raise ValueError(f"Invalid installed vermagic or missing module signature: {name}")


def kernel_image(out, config, revanta=None, wlan="n", audio="n", amps="n"):
    release = revanta if revanta is not None else RELEASE
    boot = out / "arch/arm64/boot"
    image = gzip.decompress((boot / "Image.gz").read_bytes())
    if image != (boot / "Image").read_bytes() or image[56:60] != b"ARM\x64":
        raise ValueError("Expected matching compressed and raw ARM64 images")
    banner = b"Linux version " + release.encode() + b" "
    if banner not in image:
        raise ValueError(f"Expected Linux version {release}")
    if revanta is not None:
        check_arm64_prologue_safety(image)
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
        check_revanta_modules(out, modules, image, wlan, audio, amps)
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
        if item in AUDIO_MODULES or item in AMP_MODULES or item == KHEADERS_MODULE:
            if b"\0name=" + path.stem.encode() + b"\0" not in data:
                raise ValueError(f"Unexpected module name in {item}")
    if b"CONFIG_MODULE_SIG_ALL=y" in config.splitlines():
        check_installed_modules(out, release, modules)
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
    parser.add_argument("--audio", choices=("y", "m", "n"),
                        help="expected Revanta SM6150 audio build mode (default n)")
    parser.add_argument("--amps", choices=("y", "m", "n"),
                        help="expected Revanta CS35L41 build mode (default n)")
    parser.add_argument("--stage", choices=("row", "net", "core", "fcm7"), default="row")
    parser.add_argument("--cfi-permissive", action="store_true",
                        help="expect permissive CFI for an fcm7 bringup build")
    parser.add_argument("--dt-profile", choices=("row", "zui12"), default="row")
    args = parser.parse_args()
    if (any((args.wlan, args.audio, args.amps)) or args.stage != "row") and args.revanta is None:
        parser.error("--wlan, --audio and --amps require --revanta")
    if args.cfi_permissive and args.stage != "fcm7":
        parser.error("--cfi-permissive requires --stage fcm7")
    wlan = args.wlan or "n"
    audio = args.audio or "n"
    amps = args.amps or "n"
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
        check_revanta_config(config, wlan, audio, amps)
        a17.verify(out, config, args.stage, args.action == "verify", args.cfi_permissive)
    check_profile(config, args.dt_profile, args.revanta)
    trees(out, args.action == "trees", reference, args.revanta, args.dt_profile)
    if args.action == "verify":
        kernel_image(out, config, args.revanta, wlan, audio, amps)


if __name__ == "__main__":
    main()
