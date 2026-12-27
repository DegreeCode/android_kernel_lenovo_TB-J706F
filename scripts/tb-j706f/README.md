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
