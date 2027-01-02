# TB-J706F Revanta Kernel Build Guide

Build, verification, and packaging scripts for the **Lenovo Tab P11 Pro (`TB-J706F`, Qualcomm SM7150 / Snapdragon 730G)** Revanta 4.14.357 kernel (`next` branch, targeting LineageOS 24.0 / Android 17 on S630601 ROW firmware).

> Top-level [README](../../README) retains the upstream Linux kernel documentation.

## Host Prerequisites

Linux x86-64 host with Python 3.9+, `curl`, `tar`, GNU `make`, GCC, OpenSSL 3 development headers, `perl`, `cpio`, `xz`, `gzip`, `libdeflate-gzip`, `flex`, `bison`, `m4`, `bc`, `kmod` 31 (`modinfo`/`depmod`/`modprobe`), and `dtc` 1.7.2 (`fdtget`/`fdtput`). Optional ARM64 guest module checks additionally use `qemu-system-aarch64` and Android NDK r25c (`NDK`).

## Build & Verify (Android 17 / LineageOS 24.0)

Use an output directory outside the kernel checkout. AOSP Clang 12.0.5 (`r416183b`) is prepared automatically by `toolchain.py`.

```sh
build=../build-revanta
python3 -B scripts/tb-j706f/toolchain.py "$build"

export REVANTA_YEAR=2026 REVANTA_MONTH=12 REVANTA_BUILD=32
export DT_PROFILE=row RELEASE_SEP=.
scripts/tb-j706f/build.sh --a17 "$build" full
scripts/tb-j706f/build.sh --a17 "$build" verify
```

- **Version naming:** `RELEASE_SEP=.` produces standalone `4.14.357.revanta.2026.12.32`; set `RELEASE_SEP=-` for ROM `checkvintf` builds (`4.14.357-revanta.2026.12.32`). Always rebuild and sign all 44 modules together when changing the release string.
- **ROM integration:** The standalone `vendor/pearl_a17_wifi-perf_defconfig` leaves XZ ramdisk decompression off; LineageOS ROM builds apply the device tree's `configs/kernel/revanta.config` (`CONFIG_RD_XZ=y`) and enforce CFI, SCS, and SHA-512 module signatures.
- **Kernel size budget:** The ROW boot header leaves 16,744,448 bytes before the ramdisk. Packaging recompresses `Image` with `libdeflate-gzip` when standard gzip exceeds the limit and verifies the decompressed stream.
- **Signed module layout:** Outputs 44 stripped, SHA-512 signed modules under `vendor/lib/modules` (32 audio/Cirrus CS35L41 modules autoloaded via `modules.load`, `wlan.ko` loaded on demand by the Wi-Fi HAL, 11 additional modules on demand).

### Platform Integration Patches (`lineage24/`)

The kernel tree hosts two Android 17 compatibility patches applied automatically by `android_local_manifests_TB-J706F`'s `apply_platform.py`:

- **ART userfaultfd GC (`lineage24/art/j706f-uffd-move.patch`):** Probes `MREMAP_DONTUNMAP` / UFFD MOVE on 4.14 and falls back to COPY if unavailable.
- **Connectivity BPF (`lineage24/connectivity/` & `lineage24/objects/`):** Backports LineageOS 24.0 `netd`/`offload` eBPF objects and loader compatibility for kernel 4.14.

## Key Board Additions (`TB-J706F`)

- **Foreground Render Scheduling (`CONFIG_TB_J706F_RENDER_WALT`):**
  - `kernel/sched/cpufreq_schedutil.c`: Uses previous-window WALT group demand on Gold cores to request 1,555.2 MHz (≥60% load during the 1,209.6 MHz interaction floor) or 1,209.6 MHz (≥45% load during the 806.4 MHz placement floor) without extending Power HAL hints.
  - `kernel/sched/tune.c`: Retains EAS big-core placement preference across a 180 ms tail after boost-1 exit and a 1,500 ms boot-time interaction window (excluding `DISPLAY_UPDATE_IMMINENT` boost 10) when same-process UI leader and `RenderThread` both wake with ≥3.0 ms WALT work within 50 ms. Exempts non-critical asynchronous ART threads (`Jit thread pool`, `Profile Saver`) from `boost 1..15` forced big-core placement while keeping `HeapTaskDaemon` boosted for UFFD GC.
- **GPU Bandwidth Governor (`drivers/devfreq/governor_gpubw_mon.c`):** Guards `ram_time` and `total_time` normalizations against zero divisors while preserving accumulator resets and AB vote handling, and clears `ram_wait` on suspend so stale wait counters cannot trigger a spurious post-resume `FAST_HINT`.
- **Touch Wake (`drivers/input/touchscreen/goodix/`):** Resets stale touch slots/keys before resume IRQ re-enable and re-checks active low IRQ state after ESD recovery.
- **Power & Peripheral Hardening:** WCN3990 Wi-Fi multicast/suspend filtering, Goodix wake handling, SMB5 fast-charge/battery protection support, CS35L41 quad-speaker support, and production `ramoops` (`CONFIG_TB_J706F_RAMOOPS=y`).

## Host Unit Tests

Run all standalone host tests (including `-Wall -Wextra -Werror` + UBSan C harnesses for `tune.c`, `cpufreq_schedutil.c`, `governor_gpubw_mon.c`, and Goodix):

```sh
python3 -B -m unittest discover -v -s scripts/tb-j706f -p 'test_*.py'
```

## License & Redistribution Notices

- Kernel source is licensed under [GPL-2.0](../../COPYING). Third-party and wireless/audio redistribution notices are in [NOTICE](NOTICE) and [techpack/audio/NOTICE](../../techpack/audio/NOTICE).
- Integration files under `lineage24/` marked `Apache-2.0` are covered by [lineage24/LICENSE](lineage24/LICENSE).
- Preserve all upstream ISC and attribution notice blocks in `drivers/staging/qcacld-3.0/core/cds/{src,inc}/cds_regdomain.{c,h}` when redistributing binaries or sources, and publish `COPYING`, `NOTICE`, matching `.config`, and `SHA256SUMS` alongside release bundles.
- Never distribute proprietary Lenovo/Qualcomm firmware blobs, signing private keys, or device-specific calibration files.
