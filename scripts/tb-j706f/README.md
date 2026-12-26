# TB-J706F Wi-Fi, Android 11 ROW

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

## Check AC108 initialization on ROW

After boot, read the cached result without opening a microphone or
sending a new I²C transaction.

```sh
adb shell 'grep "^ac108:" /sys/hwinfo/hardwareinfo'
```

The bound device also exposes a read-only `init_status` file under
`/sys/bus/i2c/devices/3-0035/` where access permits.

* `probe=verified`, `probe_err=0`, `probe_id=0x4a`, `probe_writes=36` and
  `probe_checks=4` confirm initialization during probe. The driver checks
  the format, TX slots, sample rate and ADC enables by masked readback.
  A reset may return `probe_reset=-107` on this board. Programming can
  proceed only after a 20 ms delay and a successful chip ID check.
* `last` identifies the latest request. Check `stage`, `err`, `reg`, `reset`,
  `id`, `writes`, `checks` and `attempts` for its final attempt. A later
  success leaves the probe result intact. `successes` and `failures`
  count completed initialization requests, including probe, once per
  request. Compare the counts before and after a route change.
* `ready` is the driver's current initialized flag. A stop or suspend
  clears it without erasing the last result. `suspended` records the PM
  state. A missing status line or `bound=0` cannot confirm a usable device.
* `stops` and `suspends` count attempts separately. Check `stop_err` and
  `suspend_err` for the last outcome of each, and `stop_failures` and
  `suspend_failures` for cumulative errors. A successful restore after
  a failed suspend does not mean the device entered suspend.
* `unwinds`, `unwind_failures` and `unwind_err` describe rollback of
  regulator votes. The first error in the last rollback is separate from
  the initialization error, including on a failed probe.

These checks cover control transfers and selected register fields.
Microphone routing, captured audio quality and PLL lock require separate
tests.

## ROW thermal, system sleep and capture diagnostics

Read the cached status lines without forcing a temperature conversion,
starting a capture stream or requesting suspend.

```sh
adb shell 'grep -E "^(charger_thermal|system_sleep|ac108|dbmdx):" /sys/hwinfo/hardwareinfo'
```

* `charger_thermal` reports software monitoring activity and the last
  sample in tenths of a degree Celsius. `die_rc`, `conn_rc` and `pump_rc`
  retain the raw return codes. ADC5 reports integer results with +1.
  `adc_ok` counts updates with +1 on the die and connector and successful
  processing. An inactive pump can return -ENODATA. `suspend`, `disable`
  and `awake` refer to this thermal client's votes. Use the battery
  service to confirm a power source and actual charge status separately.
* `system_sleep` shows cumulative PM successes and failures and the
  boottime offset in milliseconds. Check deltas around an unplugged
  screen-off interval. A blank screen alone cannot establish suspend.
* `dbmdx` records PCM transitions. Compare the start, stop, skipped and
  failure counter deltas, check the last use case and confirm that no
  request is pending. The ordinary microphone route can bypass this DSP.

Run the focused regression on a Linux build host with Python 3 and a C
compiler from the kernel root. It extracts the ADC5, IIO, SMB1390 and
SMB5 paths, supplies simulated measurements and tests the resulting
thermal votes. No device or physical heating is required.

```sh
python3 -B scripts/tb-j706f/test_adc.py
```
