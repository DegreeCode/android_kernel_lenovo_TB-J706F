# Modular TB-J706F kernel

Use a separate build directory for each release. The target is the Wi-Fi
tablet with S630601 ROW firmware. A successful module qualification covers
kernel interfaces and the loader. Physical peripheral probing, HAL startup,
firmware calibration and Android 17 boot still need a matching vendor image.

## Build and verify

Use the [Clang 12 toolchain](README.md) and the pinned
[FCM 7 inputs](fcm7/README.md). The host needs Python 3.9+, OpenSSL 3,
kmod 31 (including modinfo, depmod and modprobe), libdeflate-gzip,
dtc 1.7.2 with fdtget and
fdtput, QEMU system arm64 and Android NDK r25c. Use an isolated Linux
builder with enough temporary space for the kernel and a 1536 MiB guest.
Export `NDK` with the path to your Android NDK r25c installation.

```sh
kit=scripts/tb-j706f
export REVANTA_YEAR=2026 REVANTA_MONTH=12 REVANTA_BUILD=23
export DT_PROFILE=row RELEASE_SEP=. JOBS=8
python3 -B "$kit/toolchain.py" "$build"
bash "$kit/phase4.sh" "$build" "$base" full
```

Here `build` is an absolute directory outside the checkout. Set `base` to
the pinned `t/android-4.14` directory. Use `verify` instead of `full` to
repeat all checks without changing the package. For a checkvintf build
select `RELEASE_SEP=-` before compiling and use that value throughout.
This changes the version separator only. The standalone defconfig leaves
XZ ramdisk support off. For a ROM, also apply the device tree's
`configs/kernel/revanta.config` through the Lineage kernel task. Check
`CONFIG_RD_XZ=y` in the resulting kernel and use that build's modules.
Changing the kernel release requires rebuilding and signing every module.

The wrapper selects FCM 7, all three driver groups as modules, -O2, LLVM,
enforced CFI, SCS and mandatory SHA-512 module signatures. It disables the
temporary boot audit and audio diagnostics. The underlying `build.sh --a17`
full/verify steps also stage/check the package for this configuration.
The wrapper additionally runs the FCM matrix, CFI/SCS ELF and ARM64 guest
checks. The modular defconfig keeps
function symbols and omits data symbols from embedded kallsyms to fit
the ROW v2 kernel-to-ramdisk spacing. Full symbols remain in System.map.
The built-in RAM boot fragment retains CONFIG_KALLSYMS_ALL.

## Module set and load order

The ROW output is `$build/out-wlan-module/phase4`. Keep the entire
directory together. Check it from that directory with
`sha256sum -c SHA256SUMS`.

* `Image.gz`, the embedded configuration's matching `.config`, the public
  signing certificate and the raw base and overlay tables belong together.
  The package may recompress Image with libdeflate. Its gzip stream must
  decode to the same ARM64 image and fit in 16,744,448 bytes. Use the
  checked package copy when assembling a ROW boot image.
  The tables omit RTIC data, AVB and partition padding. No signing key,
  boot ramdisk, proprietary firmware or calibration is included.
* `vendor/lib/modules` contains the 44 stripped, signed modules, flattened
  for Android. Its `modules.dep` uses absolute vendor paths. The generated
  `modules.load` contains the audio startup sequence only. The Wi-Fi HAL
  requests `wlan.ko` separately and the 11 other modules are on demand.
  Keep the ROW ADSP firmware trigger after the required audio modules.
* `modules.order` records Kbuild link order. `load-order.txt` is the
  dependency-ordered plan for exercising **all** modules in the guest.
  Do not use this diagnostic list for unconditional Android autoload.
  `modules.json` includes the release, SHA-256 hashes, symbol counts,
  direct imports by module and the kmod resolution for every request.
* Verification checks the actual CMS payload against the certificate
  embedded in Image. A module's release, flags, architecture, symbol CRCs,
  direct dependencies, depmod closure and kmod lookup must agree. The
  verifier independently recreates the expected package from Kbuild
  outputs and compares every file, including the load lists.

The guest uses the exact production Image and a temporary initramfs.
QEMU's virtual hardware does not provide Qualcomm peripherals. Guest
module initialization failures are reported separately from the static
checks. Before loading the ordered set, the guest must reject an unsigned
Kbuild object with ENOKEY. Success requires 44 zero return codes and 44
live modules. Exit 3 means the complete sequence ran with one or more
failed initializations matching known WLAN or 11ad diagnostics. The
checker requires the matching initcall and message during that request.
The message identifies the failed step. EINVAL alone cannot establish
whether the hardware is absent. A 42/44 result remains incomplete.
Other failures are fatal.
Never deploy this test initramfs to a tablet.

## Android 12 ZUI comparison

`DT_PROFILE=zui12` selects the Android 12 based ZUI 14.0.280 profile.
It uses a separate output directory ending in `-zui12`, a distinct
kernel release suffix and `CONFIG_TB_J706F_ZUI12=y`. Keep its kernel,
modules and device trees isolated from the ROW package. To compare the
device trees alone, use the same toolchain and version variables as above.

```sh
DT_PROFILE=zui12 A17_STAGE=fcm7 WLAN_MODE=m AUDIO_MODE=m AMP_MODE=m \
    "$kit/build.sh" --a17 "$build" dtbs
```

Both profiles share four Pearl base trees and validate all 15 base tree
positions. The ordered 32-entry overlay tables differ. ZUI changes the
panel synchronization, initial brightness, camera flash wiring and
Goodix axis mapping. A matching table does not qualify a different
firmware stack for ROW deployment.

## Verify modules in a ROW vendor image

Use `verify_vendor.py` with the **ROM build** of the kernel. The
checkvintf release suffix begins with `-revanta` and the kernel must
support the XZ ramdisk. Use the matching bundle from the same build,
including the public module certificate and the final Android module
indexes. Verify the bundle checksum against the original build record
before extracting it.

Run offline on an isolated build host with Python 3.9+, OpenSSL 3 and
e2fsprogs. For a sparse Android image use `simg2img` to obtain a raw
ext4 copy first. The following example uses an unsparsed `vendor.img`
and a new temporary directory. Keep the extracted files private.

```bash
set -e
umask 077
scratch=$(mktemp -d)
mkdir "$scratch/vendor"
python3 -IB "$ANDROID_BUILD_TOP/external/avb/avbtool.py" verify_image --image "$IMAGE_DIR/vendor.img"
e2fsck -fn "$IMAGE_DIR/vendor.img"
debugfs -R "rdump / $scratch/vendor" "$IMAGE_DIR/vendor.img"
python3 -IB scripts/tb-j706f/verify_vendor.py "$BUNDLE" "$scratch/vendor" \
    --platform-init "$ANDROID_BUILD_TOP/system/core/rootdir/init.rc"
```

The verifier compares the flat vendor modules and indexes with the
bundle, checks each module's signature against the certificate in
the kernel, and checks the ROW init actions. The first-stage mount
makes the vendor partition available for a synchronous `early-init`
modprobe. The 32 audio entries include the Cirrus library and codec,
APR, the ADSP loader and the machine driver. Wi-Fi stays outside
`modules.load`. The `fs` and `late-fs` actions precede the single
`early-boot` request to `/sys/kernel/boot_adsp/boot`.

The init check reads the supplied platform init.rc and vendor/etc/init
RC files. Vendor imports must resolve inside that scanned set. Separate
system and root imports, executable internals and property evaluation
are outside its scope. It compares mount actions by trigger, checks
slot selection and requires the three DSP core services to be enabled.
The JSON field `signature_trailer_count` counts structural checks.
Only a successful CMS verification supplies `signed_count`.

The init check covers the declared ROW actions. A successful sysfs
write queues asynchronous work. Firmware availability, DSP service
startup, the Wi-Fi HAL and SELinux enforcement need separate runtime
checks. Verify the complete AVB chain and logical partition sizes
before any device deployment.

Android reads the dependencies in each `modules.dep` line from right
to left. The checker allows different orders for independent modules
and rejects late prerequisites. Review `android_ignored_aliases` in the
JSON report. Android's toolbox ignores alias records with embedded
spaces, including four legacy Tabla I²C names in the ROW build. Their
owner `wcd_core_dlkm` is requested explicitly by `modules.load`.
