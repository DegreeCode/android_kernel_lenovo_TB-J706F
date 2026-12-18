# Lenovo TB-J706F Android 17 kernel

This is an experimental source port for the original Wi-Fi Tab P11 Pro, identified by SM7150 with platform ID 366 and board ID 34. It targets Android 17 userspace with a 4 KiB ARM64 kernel. It is a custom kernel based on Android Common Kernel (ACK) sources. It has no certified GKI binary or KMI guarantee.

**Do not flash this output.** The device tree describes a single assembled board. The existing Lenovo bootloader normally selects a base DTB plus a Lenovo overlay. The stock overlay must not be applied to this new tree. Safe bootloader handoff, the boot image layout, board power management, encrypted storage and Android userspace have not been validated on hardware. A 4.14 binary module cannot be reused on 6.18. Keep vendor binaries and firmware out of this repository.

## Build

Use a separate empty output directory. The development environment uses Debian 13 x86-64, Clang and LLVM 19.1.7, GNU make, GCC, binutils, flex, bison, bc, perl, Python 3, dtc with fdtget, fdtput and fdtoverlay, libelf, libdw, libssl, zlib, zstd and pahole 1.30. Install the matching LLVM tools together on PATH. The C Binder implementation is built in. The optional Rust Binder module is disabled.

```sh
out=../out-pearl-6.18
scripts/tb-j706f/build-android17.sh "$out" full
scripts/tb-j706f/build-android17.sh "$out" verify
python3 -B scripts/tb-j706f/tests/gt7386.py "$out/tests"
python3 -B scripts/tb-j706f/tests/gt7386-pm.py "$out/tests"
python3 -B scripts/tb-j706f/tests/bq27541.py "$out/tests"
scripts/tb-j706f/build-android17.sh "$out" vm
```

The build merges `arch/arm64/configs/gki_defconfig` with `tb-j706f.fragment`. Use `config` or `dtbs` to stop earlier. The verify step creates invalid temporary copies of the DTB to check error handling. Set JOBS for local parallelism. The virtual test uses qemu-system-aarch64 with TCG and a tiny freestanding init on the generic virt machine. It exercises a subset of Android kernel interfaces. It has no access to storage devices, no Android framework and no Qualcomm peripheral emulation.

For the optional storage test run `bash scripts/tb-j706f/tests/vm-storage.sh "$out"` with mke2fs, mkfs.f2fs and mkfs.erofs on PATH. It formats only fresh regular files in a private temporary directory. The VM gets a sparse initramfs, and creates filesystems on its three RAM disks. It checks fscrypt v2, key removal, encrypted readback across a remount and independently computed fs-verity digests on ext4 and F2FS. It reads a compressed EROFS fixture and checks that a write open fails. This does not exercise the physical UFS host, inline crypto engine, wrapped keys, Android vold or existing user data.

Both virtual tests use a VM-specific cache overlay and require successful X.509 keyring initialization. The VMs request module signature enforcement. The production boot policy is unchanged.

With dtschema installed, run `bash scripts/tb-j706f/tests/dt-schema.sh "$out"` for a full schema check on the compiled board. The test requires both valid properties and matching compatible strings. It was tested with dtschema 2026.12.

Keep `Image.gz`, `sm7150-lenovo-tb-j706f.dtb` and the matching signed modules from the same build together. Intermediate output contains a private module signing key created by kbuild. Do not redistribute the build directory. Use `modules_install` with `INSTALL_MOD_STRIP=1` to strip before signing. A boot image, a platform ramdisk, a vendor module load list, SELinux device policy and HALs are separate porting work.

## Scope

- PM6150 and PM6150L, RPMh, CPU frequency, thermal sensors, power/volume keys, SM7150 interconnects and UFS are described by the board tree. The clock table stops at 200 MHz. The removable slot is limited to 25 MHz pending BH201 support. USB starts in high-speed peripheral mode with Lenovo QUSB2 v2 tuning. The SM7150 combo PHY is described but disabled pending external redriver and Type-C orientation validation. The tests compare 17 final USB2 register values and 109 USB3 entries, including the tables in the compiled ARM64 object. Equal settings do not establish analog signal quality, reset sequencing or link speed.
- The CPU frequency tables match the observed ROW operating points up to 1804.8 and 2208 MHz. The board checks cover the two GENI DMA providers and their SMMU links, 25 thermal sensor connections, CPU cooling maps and two PMIC temperature alarms. These are wiring checks. Actual throttling and alarm handling require a hardware test.
- The external TI BQ27541 on SE9 reports battery measurements. The pack retains its factory calibration. DT-based data memory updates are disabled. The bus is also shared with charging hardware, which this board description leaves unbound. Gauge telemetry alone cannot manage charging or protect a battery.
- The EDO RM69380 command-mode panel uses two 4-lane links, 2560 by 1600 at 60 Hz. Panel reset, supplies and commands come from the J706F hardware description. The GT7386 I2C input driver checks the controller identity and parses finger and stylus reports. It uses the controller's resident firmware. The optional double-tap wake path follows the display panel and system sleep state. It defaults to disabled. Android needs to set the I2C device's standard power/wakeup policy. No raw register or firmware write interface is exposed. The wake path requires physical confirmation on this firmware.
- The GPU and remote processors remain disabled pending firmware and memory validation. The board-specific GPU entry selects the A618 GMU and A630 SQE. Keep the signed a615_zap.mdt and its segments together under the board firmware path, from the same firmware revision as the tablet. Wireless modules alone do not provide working wireless service. Audio, cameras, secure biometric services, cover, charging control, hardware acceleration and suspend/wake require further integration. Never assume a successful compile establishes safe operation.

## Provenance

The upstream base is [android17-6.18 at 1be461761da4](https://android.googlesource.com/kernel/common/+/1be461761da457d16820699659fafe732a29d549), version 6.18.39, Git tree `1016c0df801c520cb0d176d66c5bf6107a7ad542`. Two upstream self-test key fixtures in tools/testing/selftests (sgx/sign_key.pem and net/ovpn/data64.key) are excluded from the published import. The unrelated SGX and OpenVPN tests require their original fixtures.

The SM7150 additions are adapted from the [SM7150 upstreaming series](https://lists.infradead.org/pipermail/linux-phy/2025-April/021732.html) and [SM7150 Linux 6.18](https://github.com/sm7150-mainline/linux/tree/118ba47d5ce714f3ce37d3f3857f4ba28f86cc1f). The SM7150 compatibility entries are based on the binding changes in that series. The UFS selector also covers SM7150 and the IPA state entries explicitly describe two-cell specifiers. The SoC description is based on commit `1246f14197de06973bf10846a31f7b43a5cdeb1d`. The board port uses the manufacturer's SDMMAGPIEP IDP sources in the preserved [Android 12 tree](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/00332e9062a5e18049705e169a0a7d6d7620ae027c8d645c992a777452e46879/arch/arm64/boot/dts/qcom), specifically the display, pinctrl, regulator and USB definitions. The stock firmware was used for comparison. No binary firmware is included.
