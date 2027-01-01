# TB-J706F Revanta, Wi-Fi, audio and Android 11 ROW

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

See [release files and redistribution notices](RELEASE.md) for the ROW builds.

## Revanta (`next`, Android 17)

```sh
build=../build-revanta
python3 scripts/tb-j706f/toolchain.py "$build"
export REVANTA_YEAR=2026 REVANTA_MONTH=12 REVANTA_BUILD=32
scripts/tb-j706f/build.sh --a17 "$build" full
scripts/tb-j706f/build.sh --a17 "$build" verify
```

Set a four-digit year, month 1–12 and positive build number for each mode.
The example produces `4.14.357.revanta.2026.12.32` from the Makefile version.
Set `RELEASE_SEP=-` for the checkvintf release `4.14.357-revanta.2026.12.32`.
Use identical settings for building and verifying.

For the complete signed 44-module workflow, use the
[Phase 4 build and verification instructions](PHASE4.md). The ZUI
comparison profile has its own output and release suffix.

A17 uses AOSP Clang 12.0.5 (r416183b, android-12.0.0_r1) by default.
Use `toolchain.py --profile all` to prepare both compilers. Select a revision
with `CLANG_TOOLCHAIN=clang-r377782d` or set `CLANG_DIR` to a toolchain
directory. Clang 10 can emit below-SP accesses with `-Os`. Revanta image
verification rejects affected prologues regardless of compiler.

`A17_STAGE=fcm7 WLAN_MODE=m` uses the standalone
`vendor/pearl_a17_wifi-perf_defconfig` with `-O2`. Built-in Wi-Fi uses
`pearl/builtin.fragment` and `-Os` for the RAM boot budget. `BOOT_AUDIT=y`
selects `audit.fragment`. For fcm7 bringup only, `CFI_PERMISSIVE=y` selects
`cfi-permissive.fragment` to log CFI mismatches. Pass `--cfi-permissive`
to direct `row.py` and `ramboot.py` checks for this diagnostic profile.
The default and the separate CFI ELF qualification check require enforcement.

Both fcm7 driver profiles disable `CONFIG_BPF_UNPRIV_DEFAULT_OFF`. ROW
network statistics need access to pinned maps during startup, and the
Android 17 netd kernel test expects this default. The kernel applies the
existing capability, object permissions and SELinux checks.

Before building the Android 17 ART APEX for this kernel, apply the
[J706F collector patch](lineage24/art/j706f-uffd-move.patch) from the
kernel root with `bash scripts/tb-j706f/lineage24/art/integrate.sh "$ANDROID_BUILD_TOP/art" --apply`.
The input is the Android 17 r1 / LineageOS 24 collector. The patch lets
ART probe MOVE on Revanta 4.14 and keep COPY when the probe fails.

`dtbs` checks the hardened config and ROW trees. `full` (default) also builds
and verifies the ARM64 image, embedded config and each module in
`modules.order`. It stages stripped modules in `OUT/modinst/lib/modules` and
checks installed vermagic and signature trailers when `MODULE_SIG_ALL=y`.
`verify` rechecks existing outputs without rebuilding.
Use a separate build directory for stock builds.

### Foreground rendering on TB-J706F

The FCM 7 board profile enables two demand-based policies. Neither names
individual apps or requires polling from userspace.

* `TB_J706F_RENDER_WALT` uses a CPU's previous WALT related-thread-group
  demand before schedtune margin. The board colocates top-app tasks.
  A maximum-capacity CPU can request 1,555,200 kHz at 60% load or more
  during the 1,209,600 kHz interaction minimum, or 1,209,600 kHz at
  45% or more during the 806,400 kHz fling minimum. The
  regular governor can request higher clocks. Existing policy limits,
  stale sample handling, rate limits and thermal limits still apply.
  When the board's placement value (1) drops, EAS may retain a
  per-task preference for up to 180 ms only on a boost 1 exit
  (covering 1 -> 0 and 1 -> 10 -> 0 timed fling tails). A 15 -> 0
  tap instead relies on the interaction window below, and 30 -> 0
  or 20 -> 0 does not arm this timed tail. This is limited to waking
  process leaders and RenderThread in the colocated, prefer-idle
  group with a sleep of at most 40 ms and at least 2.5 ms of scaled
  CPU work across the current and previous WALT windows. It does not
  change the CPU frequency floors. Wakeups cannot extend the
  deadline.
  Within the colocated group, a 1500 ms interaction window supports
  independent corroborated placement after the timed tail is
  inactive or expires. The window is refreshed only when boost 1 or
  a value >= 15 is involved as the previous or next boost, never on
  DISPLAY_UPDATE_IMMINENT boost 10. Because the deadline uses boot
  time, a long suspend can expire the window, while a short suspend
  preserves the remaining boot-time headroom. The UI process leader
  and RenderThread of the same thread group must both wake with at
  least 3.0 ms of scaled CPU work within 50 ms of each other;
  single-thread UI or video wakes do not qualify. The same
  colocate, prefer-idle, boost-enabled and WALT preconditions apply.
  At placement and utilization-margin boosts from 1 through 15
  (INTERACTION_PLACEMENT=1, DISPLAY_UPDATE_IMMINENT=10,
  INTERACTION=15), colocated non-leader non-kernel ART
  `Jit thread pool` and `Profile Saver` threads are exempted. The
  exemption removes the per-task schedtune margin and forced
  big-core placement checks in fair.c, while CPU-wide schedtune
  boost, normal unboosted WALT capacity placement and migration
  remain intact. LAUNCH=30 and EXPENSIVE_RENDERING=20 stay boosted,
  as do `HeapTaskDaemon` (UFFD GC mutators can fault on compacting
  pages and block on it), `FinalizerDaemon`, process leaders,
  `RenderThread` and `ComponentLayout`.
The `gpubw_mon` governor accumulates samples below `LONG_FLOOR`; once
`total_time >= LONG_FLOOR`, zero `ram_time` or a 32-bit-wrapped
`total_time` avoids division by zero, still resets all four accumulators,
and updates AB only according to the width/hint rules. Suspend also
clears `ram_wait` with the other three bus accumulators so stale wait
time cannot cause a spurious `FAST_HINT` on the first completed window
after resume. `test_gpubw_mon.py` compiles the extracted governor
functions and checks these cases on the host.

### Pearl ramoops guest checks

Both fcm7 profiles enable `CONFIG_TB_J706F_RAMOOPS`. The stock Pearl
reservation supplies four 256 KiB regions for records, console, ftrace
and pmsg. Only `BOOT_AUDIT=y` enables the diagnostic markers.

With NDK r25c, QEMU system ARM and the device tree tools, run from the
kernel root with the uncompressed Image and its exact release.

```sh
for mode in dt params pearl reusable mapped wrong-size override zero; do
    bash scripts/tb-j706f/virt/check-ramoops.sh . "$image" "$release" "$mode" production || exit 1
done
```

Omit the final argument for an audit kernel. The default mode is `dt`.
The `pearl` guest uses a synthetic 3584 MiB virt machine with no ramoops
arguments. The next three modes reject a reusable, mapped or undersized
pool. The last two check explicit address and zero-size overrides.
Headless production guests check the kernel release and prior run marker
internally. QEMU reports a reset followed by poweroff for a round trip
and only poweroff for an unclaimed pool. A timeout fails the check.

### Phase 1C amplifiers, audio and Wi-Fi on the ROW kernel

See [Phase 2 profiles and tests](PHASE2.md) for the opt-in network and core settings.

`--a17` applies the driver selections to the output config and leaves the
ROW defconfig unchanged. `WLAN_MODE` defaults to `y`. `AUDIO_MODE` follows
`WLAN_MODE`, and `AMP_MODE` follows `AUDIO_MODE`. Each dependent mode
must match its parent or be `n`. Use the same modes and build number
for `dtbs`, `full` and `verify`.

| WLAN_MODE | AUDIO_MODE | AMP_MODE | Output under BUILD_DIR | Expected modules |
| --- | --- | --- | --- | --- |
| `y` | `y` | `y` (default) | `out-wlan-builtin` | 12, including `kernel/kheaders.ko` |
| `m` | `m` | `m` | `out-wlan-module` | 44, including `wlan.ko`, 30 Qualcomm and 2 Cirrus modules |
| `y` | `y` | `n` | `out-wlan-builtin` | 12, Phase 1B without amplifiers |
| `m` | `m` | `n` | `out-wlan-module` | 42, Phase 1B without amplifiers |
| `y` | `n` | `n` | `out-wlan-builtin` | 11, built-in Wi-Fi only |
| `m` | `n` | `n` | `out-wlan-module` | 12, including `wlan.ko` |
| `n` | `n` | `n` | `out-row` | 11, Revanta baseline |

The output directory depends only on `WLAN_MODE`. Use separate build
roots to keep multiple audio or amplifier variants for comparison.
For example, with the toolchain and version variables set as above,
build and recheck the complete module set with these commands.

```sh
WLAN_MODE=m scripts/tb-j706f/build.sh --a17 "$build" full
WLAN_MODE=m scripts/tb-j706f/build.sh --a17 "$build" verify
# Separate processes keep the two different check_elf modules isolated.
for suite in . fcm7 virt lineage24/objects/qa lineage24/objects/runtime lineage24/platform; do
    python3 -B -m unittest discover -s "scripts/tb-j706f/$suite" || exit 1
done
```

#### Cirrus CS35L41 quad speakers

The [Cirrus Logic drivers](https://github.com/CirrusLogic/linux-drivers/tree/a26d9c6a30d77fcf75755c4617865bb5eef9a70e/sound/soc/codecs)
provide the CS35L41 and WM ADSP source baseline. The voltage protection
mixer controls use the [AOSP MSM codec](https://android.googlesource.com/kernel/msm/+/0e562665b49ed90edf58249959e03c682bd81e05/sound/soc/codecs/cs35l41.c)
as a reference. The [Pearl codec port](../../sound/soc/codecs/cs35l41/)
and [SM6150 machine driver](../../techpack/audio/asoc/sm6150.c) bind
`SPK1` through `SPK4` in I2C address order `0x40` through `0x43`.
The four amplifiers share two TERT MI2S slots at 48 kHz.

The verifier checks both `CONFIG_SND_SOC_CS35L41` and
`CONFIG_SND_SOC_CS35L41_I2C`. For `AMP_MODE=y`, it checks that the
I2C driver registers at initcall level 6 before the SM6150 machine
driver, that `wm_adsp_protection_check` is present in `System.map`,
and that neither Cirrus module remains in the built-in output.
For `AMP_MODE=m`, it checks the paths, internal names and vermagic of
`cirrus_wm_adsp.ko` and `cirrus_cs35l41.ko` under
`sound/soc/codecs/cs35l41/`. Direct calls to `row.py --revanta` must
specify `--amps y` or `--amps m` for Phase 1C. Its default is `n`.

Before testing playback, confirm all four probes, the S630601 protection
firmware and per-speaker tuning, the HAL's device-specific calibration
and the voltage protection settings. The driver checks the ROW firmware
and tuning digests, keeps the output muted during the DSP handshake and
latches off the affected amplifier on a protection fault. Stop testing
if any check fails. Keep firmware and calibration data on the device.
Build checks cannot confirm audible output, channel routing on rotation
or recovery after suspend. With `AMP_MODE=n`, the Pearl tertiary links
reject startup.

#### Qualcomm audio

The [SM6150 source](https://git.codelinaro.org/clo/la/platform/vendor/opensource/audio-kernel/-/tree/0bee762563a44d3a824360c4bb7359ae039ad793)
is pinned by the same 16400 manifest as WLAN. The in-tree Kbuild groups
the SM6150 sources into 30 composite objects and uses the matching private
configuration header. The PDR notifier chain is initialized before APR and
the loader. Firmware loading still starts asynchronously when the ROW
early-boot action writes to `/sys/kernel/boot_adsp/boot`.

The built-in test profile moves the compressed kernel header archive to
`kheaders.ko` to leave room for the audio code in the RAM image.
`/sys/kernel/kheaders.tar.xz` is unavailable until that matching module
is loaded. The embedded kernel configuration remains enabled. The module
profile retains built-in kernel headers. Stock modules use different
filenames and symbol CRCs. Never mix these profiles.

The Pearl card keeps the ROW PCM ordering and primary microphone controls.

With an explicitly authorized device, capture a baseline on stock ROW and
compare after temporary boot. Use fresh output paths outside the checkout.

```sh
python3 scripts/tb-j706f/sensors.py --adb --save "$build/stock-sensors.json"
python3 scripts/tb-j706f/sensors.py --adb --compare "$build/stock-sensors.json" --out "$build/audio-sensors.json"
```

The comparison uses SensorService names and types, unique handles and
the HAL total. Flags also use hexadecimal notation, so counting every
`0x` token overcounts the sensors. Recent event counts depend on which
clients are active and are reported separately.

For a five-second event test, build `sensor_events.c` with an Android
NDK toolchain outside the kernel object directory.

```sh
aarch64-linux-android30-clang -O2 scripts/tb-j706f/sensor_events.c -landroid -o "$build/sensor-events"
```

Run the probe as the Android shell on the authorized ROW device and
remove the temporary executable afterwards. It reports only the event
counts for acceleration, rotation rate, magnetic field, ambient light
and proximity, in that order. Exit 0 means all five delivered events,
1 indicates missing events, and 2 indicates a test error. This does
not test measurement accuracy, placement or calibration.

#### WCN3990 Wi-Fi

The built-in profile queues host registration once both late init and
the ICNSS platform probe have run, in either order. ICNSS starts the
device probe when firmware is ready. This avoids depending
on a userspace write to `/sys/kernel/boot_wlan/boot_wlan` on a system
configured for `wlan.ko`. The module profile uses normal module init.
Verify firmware loading, `wlan0`, HAL startup, traffic on both bands
and suspend/resume separately on the device. A successful build does
not establish any of these, or verify signer trust or ROM packaging.

The firmware interface includes `wmi_iface_link_stats.time_slice_duty_cycle`.
The vendor netlink enum in `qca_vendor.h` ends at attribute 82 and defines
neither the ID nor the encoding of
`QCA_WLAN_VENDOR_ATTR_LL_STATS_IFACE_INFO_TS_DUTY_CYCLE`.
`wlan_hdd_stats.c` therefore omits it. WifiHAL should accept a missing
value on this driver and retain the other interface statistics. A guessed
ID could collide with another attribute. A constant percentage would
misreport time sharing. Check the HAL parser separately before attributing
`nl_recvmsgs -5` or an ICNSS suspend retry to this missing field.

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

For the built-in Phase 1C profile, `ramboot.py` expects audio and
amplifiers by default. Pass `--amps n` for Phase 1B or `--audio n`
for Wi-Fi only. These command-line options select the expected profile
independently of the build script's environment variables. The tool
checks the stock digest and revalidates the built-in build. By default it
preserves the stock header settings, command line and ramdisk, replaces
the kernel and base DTBs, and updates the v2 image ID. If the standard
`Image.gz` exceeds the spacing between the ROW load addresses, it
recompresses the same raw Image and checks the decompressed bytes.
This size check is a conservative packaging rule. Bootloader behavior
still needs hardware testing. The output contains the stock ramdisk and
has no AVB footer. Keep it private and use it only for temporary RAM
testing. Never flash or publish this file.

For an authorized single-speaker RAM test use `--solo N` (1 through 4).
This appends only `cirrus_cs35l41.solo=N` to the ROW command line.
The diagnostic driver rejects invalid selectors and keeps all outputs
muted if a built-in driver still probes after a parse error. The DT
address must match the I2C speaker index. The HAL must preserve the
factory channel order. In-range resistance values carry no channel ID,
so the kernel cannot detect a swap between two such values.
The selector is fixed at boot. It can only exclude other amplifiers.
Their `isolated_off` markers require both hardware mute and global
power disabled. Verify all three markers and the intended `solo`
address before opening a silent stream. Require `running` only on the
selected output before any audible signal. An ignored boot option,
any fault or a status mismatch must stop the test. Never select the
factory ASP bypass. A normal boot without the selector restores all
four routes and retains the same DSP, calibration and supply checks.

## Stock S630601 (Android 11)

Use the original 4.14.190 sources and ROW config for stock builds.

```sh
build=../build-row
python3 scripts/tb-j706f/toolchain.py --profile row "$build"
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

### Android 17 display and service checks

Revanta ROW and ZUI12 overlays report 248 × 155 mm for all three Pearl
panel variants. The stock ROW comparison in `row.py` defines
`TB_J706F_STOCK_DT` to reproduce the original overlay bytes. Check the
active DRM connector's physical size separately from Android's logical DPI.

For GLINK, `IRQF_NO_SUSPEND` keeps the shared interrupt handler running
to drain messages and wake blocked writers. `enable_irq_wake()` configures
hardware wake. Together they trigger the diagnostic in `irq_may_run()`.
Removing the flag would let the IRQ core defer messages until resume.
Removing wake enable could lose remote wakeups. Before changing either,
verify suspend-time traffic and wake delivery for ADSP, CDSP and modem.

Use a saved console-ramoops file from the matching boot. This offline
summary omits raw messages and identifiers. Compare captures over the
same boot interval. A short or wrapped console cannot prove success.

```sh
awk '
/dsi FIFO UNDERFLOW/ { underflow++ }
/failed wait_for_idle/ { idle++ }
/ESD recovery already pending/ { esd++ }
/vendor\.media\.omx.*received SIGABRT/ { omx++ }
/wlan: ON timed out/ { timeout++ }
/wlan: Unloading driver/ { unload++ }
/bad ioctl: -1072934383/ { rpc++ }
END {
    printf "underflow=%d idle=%d esd=%d omx_abort=%d wlan_timeout=%d wlan_unload=%d rpc_probe=%d\n", \
           underflow, idle, esd, omx, timeout, unload, rpc
}' "$console"
```

- Check splash handoff, first composition, rotation and suspend/resume on
  the panel. Correlate DSI errors with SDE performance votes and frame
  events. QEMU cannot exercise these paths.
- For OMX, compare the abort message and backtrace with the VIDC/HFI log.
  With DEBUG_FS disabled, failure to create the VIDC debugfs directory
  does not abort instance creation. Property denials alone do not identify
  the failing call.
- The older generic `Timed-out!!` line immediately before WLAN unload
  can indicate the `/dev/wlan` ON wait. New logs report the wait length
  and driver state. Check probe, firmware and recovery messages before
  this point. Confirm association and data transfer after startup.
- Rate limiting the FastRPC probe message changes the number of lines,
  not ioctl support. Check successful client operations separately.
