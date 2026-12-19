# Lenovo Tab P11 Pro Wi-Fi (TB-J706F)

The `next` branch is an experimental ARM64 kernel port for the original
Wi-Fi model with the Qualcomm SM7150. It targets Android 17 userspace
and follows the [Android Common Kernel 6.18.y branch](https://android.googlesource.com/kernel/common/+/refs/heads/android17-6.18/).

**Do not flash the build output.** A full Android 17 boot, access to
existing encrypted storage and board power management still need
validation on the tablet. This port has no GKI certification. Use only
modules built with the matching kernel.

## What runs on the tablet

The separate [v19 RAM diagnostic](scripts/tb-j706f/diagnostic/README.md#v19-row-hardware-result)
displayed 32 frames over eight seconds on a 6 GiB ROW tablet. Both
halves of the display updated, the boot logo returned and automatic
refresh resumed. The test reused the framebuffer set up by the firmware.
Android userspace and the Android compositor were outside its scope.

The installed 4.14 driver identified the Goodix GT7386. The
[v20 RAM diagnostic](scripts/tb-j706f/diagnostic/README.md#v20-row-hardware-result)
found the touch pins and serial clock unprepared at handoff. The
[v21 power observations](scripts/tb-j706f/diagnostic/README.md#v21-row-hardware-result)
confirmed the GPIO input modes and stopped serial clock. The power
providers could not confirm live supply levels, so the test left
the pins and clock unchanged. Touch input on the 6.18 port still
needs hardware validation.

The [v22 power and bias trial](scripts/tb-j706f/diagnostic/README.md#v22-row-hardware-result)
opened and released both power handles. GPIO6 and GPIO7 had internal
pull-downs. The trial left them unchanged because power ownership
and independent external pull-ups could not be confirmed.

## Build the Android 17 kernel

Install the tools in the [device build guide](scripts/tb-j706f/README.md#build).
From the repository root, choose a new output directory outside the source tree.

```sh
out=../out-tb-j706f
scripts/tb-j706f/build-android17.sh "$out" full
scripts/tb-j706f/build-android17.sh "$out" verify
```

The build produces `Image.gz`, the board device tree and kernel modules.
The verification step checks the configuration, module compatibility and
board data. Keep the output directory private because it contains a
generated module signing key.

The regular development build is `6.18.68-android17-6-revanta-26.12.2`.
Android reads the KMI version `6.18-android17-6` from this name. The
Revanta suffix records the year, month and build number. The v28 RAM
diagnostic uses the short name `6.18.68-revanta-26.12.2` and has no
loadable modules.

Development stays on `next`. RAM diagnostics receive no release tags.
Release tags are reserved for builds whose basic features work in
everyday use on the tablet. Minor issues and gaps in optional features
can be documented in the release notes. Version `26.12.1` is retired
and remains available for historical verification only.

## Repository guide

| Path | Purpose |
| --- | --- |
| [Board device tree](arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dts) | Tablet hardware and connections |
| [Board configuration](arch/arm64/configs/tb-j706f.fragment) | Device settings applied to the ARM64 GKI configuration |
| [Device guide](scripts/tb-j706f/README.md) | Build requirements, tests, hardware support and source history |
| [RAM diagnostics](scripts/tb-j706f/diagnostic/README.md) | Separate test profiles, procedures and results |
| [Linux README](README) | General kernel documentation |
| [Android Common Kernel contribution guide](Documentation/process/android-common-kernel.md) | Original upstream patch instructions |

This repository includes the full Linux and Android common source layout.
Directories such as [GKI](gki/README.md), [Microdroid](microdroid/README.md)
and [samples](samples/) come from that shared base. The
[port history](scripts/tb-j706f/README.md#provenance) records the original
import and device-specific sources.

The stable Lenovo 4.14 kernel is on `android12` at `00332e9062a5`.
The earlier ZUI port is on `android12-rc1` at `8bb87b82be5d`.
The `android10` and `android11` branches preserve the earlier baselines.
Continue development on `next`.
