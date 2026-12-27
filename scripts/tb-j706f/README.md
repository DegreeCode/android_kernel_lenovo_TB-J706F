# TB-J706F Wi-Fi, Revanta and Android 11 ROW

Reference firmware is TB-J706F_S630601_230828_ROW_SVC. The starting
point is Lenovo's Android 10 kernel with the device changes carried to
Qualcomm msm-4.14 (f9be2ad0aedd9a6fd60333fecbfaa79d966a1d1f).
The ROW defconfig is derived from the configuration embedded in boot.img.
The DRM core predates the client and bootsplash backport and follows Qualcomm
b5ac6672ec124b77cbc7e8db1b1fa2c7e5ae13bd. The KGSL range interface comes
from 7e54232c2f344da8d99aa3dbc6206fc285255b74. These references describe
the port and do not identify Lenovo's exact build revision.

Use a Linux x86-64 host with Python 3.9+, curl, tar, GNU make, GCC,
OpenSSL development headers, Perl, cpio, xz, gzip, flex, bison, m4, bc
and dtc 1.7.2.
From the checkout root, use an output directory outside the source tree.

## Revanta (`next`, Android 17)

```sh
build=../build-revanta
python3 scripts/tb-j706f/toolchain.py "$build"
export REVANTA_YEAR=2026 REVANTA_MONTH=12 REVANTA_BUILD=6
scripts/tb-j706f/build.sh --a17 "$build" full
scripts/tb-j706f/build.sh --a17 "$build" verify
```

Set a four-digit year, month 1–12 and positive build number for each mode.
The example produces `4.14.357.revanta.2026.12.6` from the Makefile version.
`dtbs` checks the hardened config and ROW trees. `full` (default) also builds
and verifies the ARM64 image, embedded config and each module in
`modules.order`. `verify` rechecks existing outputs without rebuilding.
Use a separate build directory for stock builds.

### Phase 1A Wi-Fi on the ROW kernel

`--a17` starts from the ROW configuration and applies the WLAN selection
to the output config. The stock defconfig stays unchanged. Use the same
`WLAN_MODE` for `dtbs`, `full` and `verify`.

| WLAN_MODE | Output under BUILD_DIR | Expected result |
| --- | --- | --- |
| `y` (default) | `out-wlan-builtin` | WCN3990 built into Image, 11 other modules |
| `m` | `out-wlan-module` | 11 existing modules plus `drivers/staging/qcacld-3.0/wlan.ko` |
| `n` | `out-row` | Revanta baseline without qcacld, 11 modules |

```sh
WLAN_MODE=m scripts/tb-j706f/build.sh --a17 "$build" full
WLAN_MODE=m scripts/tb-j706f/build.sh --a17 "$build" verify
python3 -B -m unittest scripts/tb-j706f/test_row.py
```

The built-in profile queues host registration once both late init and
the ICNSS platform probe have run, in either order. ICNSS starts the
device probe when firmware is ready. This avoids depending
on a userspace write to `/sys/kernel/boot_wlan/boot_wlan` on a system
configured for `wlan.ko`. The module profile uses normal module init.
Verify firmware loading, `wlan0`, HAL startup, traffic on both bands
and suspend/resume separately on the device. A successful build does
not establish any of these, or verify module signing or ROM packaging.

The source revisions below come from the [CodeLinaro SMxxx0 QSSI14
manifest](https://git.codelinaro.org/clo/la/la/vendor/manifest/-/blob/35425fcb4cc6e78b649ed522171d2279df8ef6d6/LA.UM.9.1.r1-16400-SMxxx0.QSSI14.0.xml#L72-74).
Use these revisions when comparing local integration changes against
upstream. The matching tag in the common repository points at the CLD
tree instead of the common code.

| Source under `clo/la/platform/vendor/qcom-opensource/wlan` | Git commit | Imported paths under `drivers/staging` |
| --- | --- | --- |
| `qcacld-3.0` (5.2.022.12B) | `8355370420f2697b0be7d463a34e0f34ab892305` | `qcacld-3.0/` |
| `qca-wifi-host-cmn` | `5aaf90880672251593118349026c0b0e5693a560` | `qca-wifi-host-cmn/` |
| `fw-api` | `d0dd031c1ba1bb112c9ecc328e81682fed14ceb6` | `fw-api/fw/` (interface headers only) |

The ICNSS/SNOC path uses the default profile and the existing ROW
firmware. The driver build uses the user variant and disables the
timestamp and Git history tag. Other chipsets' hardware descriptor
trees, firmware binaries, MAC addresses and board calibration files
are outside this import.

### Private RAM test image for S630601

After a successful built-in build, use the original unmodified S630601
`boot.img` and a new output path outside the repository. Install
`libdeflate-tools` on the build VM for the high-compression fallback.

```sh
python3 scripts/tb-j706f/ramboot.py "$build" "$stock_boot" "$build/boot-wlan-ram.img"
```

This checks the stock digest and revalidates the built-in build. It
preserves the stock header settings, command line and ramdisk, replaces
the kernel and base DTBs, and updates the v2 image ID. If the standard
`Image.gz` exceeds the spacing between the ROW load addresses, it
recompresses the same raw Image and checks the decompressed bytes.
This size check is a conservative packaging rule. Bootloader behavior
still needs hardware testing. The output contains the stock ramdisk and
has no AVB footer. Keep it private and use it only for temporary RAM
testing. Never flash or publish this file.

## Stock S630601 (Android 11)

Use the original 4.14.190 sources and ROW config for stock builds.

```sh
build=../build-row
python3 scripts/tb-j706f/toolchain.py "$build"
scripts/tb-j706f/build.sh "$build" full
scripts/tb-j706f/build.sh "$build" verify
```

The prebuilt tools come from AOSP android-11.0.0_r1. The script checks
their Git tree IDs. Clang r377782d is 10.0.6, while the shipping kernel
reports 10.0.7. Set JOBS to control build parallelism (default 4).
Use dtbs for a configuration and device tree check without building Image.gz.
Append the original service ZIP to any mode for a direct comparison against
its boot.img and dtbo.img. Set archive to the ZIP path to export the
original configuration and check the build.

```sh
python3 scripts/tb-j706f/row.py extract "$build" --stock "$archive"
scripts/tb-j706f/build.sh "$build" verify "$archive"
```

The checks cover assigned Kconfig values, the concatenated 15 base DTBs,
the 32-entry Android DTBO table, the release, embedded configuration,
the expected list of 11 in-tree modules and their vermagic. The host dtc
builds all 15 bases and 32 overlays. The two sdmmagpie bases must also
match Kbuild byte for byte. Kbuild and the host checks both define
`TB_J706F_S630601` for the Pearl trees during preprocessing.
See out-row/arch/arm64/boot/Image.gz and
out-row/row-trees/ for the resulting files.

The raw device tree payloads exclude kernel-specific RTIC data, partition
padding and AVB metadata. These are build and comparison outputs only.
Matching them does not establish binary identity or successful hardware boot.
