# TB-J706F Wi-Fi kernels

## Android 11 ROW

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
builds the overlay set separately from the two Kbuild targets.
See out-row/arch/arm64/boot/Image.gz and
out-row/row-trees/ for the resulting files.

The raw device tree payloads exclude kernel-specific RTIC data, partition
padding and AVB metadata. These are build and comparison outputs only.
Matching them does not establish binary identity or successful hardware boot.


## ZUI 14.0.280 PRC (Android 12)

The system reports API 31. Its vendor partition still uses API 30 and
the kernel reports 4.14.190-perf+. Select the PRC profile explicitly.
Use the same host tools as for ROW. From the repository root run

```sh
build=../build-pearl
python3 scripts/tb-j706f/toolchain.py "$build"
scripts/tb-j706f/build.sh --zui12 "$build" full
scripts/tb-j706f/build.sh --zui12 "$build" verify
```

For direct comparison extract only boot.img and dtbo.img from the
TB-J706F_14.0.280/image directory of the 230626 service package into
a private directory outside this checkout. Set stock to that directory.

```sh
python3 scripts/tb-j706f/row.py extract "$build/reference" --zui12 --stock "$stock"
scripts/tb-j706f/build.sh --zui12 "$build" verify "$stock"
```

The PRC profile selects vendor/pearl_prc_wifi-perf_defconfig. It checks
the explicit settings in ZUI_LOCAL_VALUES and ZUI_DISABLED before comparing
the normalized configuration against all 1,804 assigned IKCONFIG values.
The unmodified input firmware is always checked with the original hash.

* CONFIG_TB_J706F_ZUI12 selects the PRC input interfaces. The factory
  touchscreen tool is disabled. Automatic firmware loading remains enabled.
* CONFIG_SECURITY_DMESG_RESTRICT starts enabled and the default SysRq
  keyboard mask is zero. Android can change both at runtime.
* The profile enables EL0 kernel isolation, SSBD support, Clang stack
  initialization, full reference count validation, stack-end checks and
  corruption checks. Hardware-specific mitigations depend on CPU support.
* Slab merging, Bluetooth High Speed (AMP) and Smack are disabled.
  SECURITY_NETWORK and NETLABEL are explicit to retain the stock SELinux
  and network settings. SCTP remains enabled for the vendor network ABI.
* Full reference counting adds seven refcount exports. Validate the stock
  module imports and the nonzero stock symbol versions independently.

The PRC tables use DTB/DTBO indices 11/19 and 12/13
(zero-based) for the two Wi-Fi boards. Do not mix the two profiles.
Outputs go to out-zui12/arch/arm64/boot and out-zui12/zui12-trees.
The same RTIC, AVB and hardware validation limitations apply.

## Optimized Wi-Fi build

The optimized profile applies `vendor/pearl_prc_wifi-optimized.config` to
the PRC defconfig. Keep its output separate from both reference builds.

```sh
build=../build-pearl-optimized
python3 scripts/tb-j706f/toolchain.py "$build"
scripts/tb-j706f/build.sh --optimized "$build" full
scripts/tb-j706f/build.sh --optimized "$build" verify
```

Use the same optional stock directory as for ZUI. The build checks the
resolved configuration, ten in-tree modules (excluding the MMC test
module), kernel release, embedded configuration and device trees. The
pinned LLVM linker and binary tools produce packed RELR relocations.
ARM64 LSE uses boot-time alternatives with LL/SC fallback.

The profile retains PAN, UAO, EL0 isolation, SSBD, module region
randomization, stack and list checks, full refcounts and slab hardening.
It favors LZ4 for ZRAM and enables FQ-CoDel and optional BBR. The
default TCP congestion control is CUBIC. UFS uses the single-queue
SCSI path with deadline scheduling and writeback throttling. Selecting
SCSI blk-mq disables disk runtime PM in this tree's blk_pm_runtime_init().
Keep the guard until the block layer supports runtime PM for blk-mq.
Removing unused drivers changes the available kernel exports. Check the
actual module versions for the target firmware before booting.

This profile omits embedded kernel headers, the MMC test driver, selected
trace and test interfaces, the large RPMh crash buffer and CPUSS dumps.
Retain the build ELF for symbol and relocation checks. Identify a running
build using its GNU build ID and `/proc/config.gz`.
