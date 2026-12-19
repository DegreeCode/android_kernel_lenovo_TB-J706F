# Lenovo TB-J706F Android 17 kernel

This is an experimental source port for the original Wi-Fi Tab P11 Pro, identified by SM7150 with platform ID 366 and board ID 34. It targets Android 17 userspace with a 4 KiB ARM64 kernel. It is a custom kernel based on Android Common Kernel (ACK) sources. It has no certified GKI binary or KMI guarantee.

**Do not flash this output.** The device tree describes a single assembled board. The existing Lenovo bootloader normally selects a base DTB plus a Lenovo overlay. The stock overlay must not be applied to this new tree. The board profile includes a ROW handoff converter, tested offline. Native bootloader handoff, the platform ramdisk, board power management, encrypted storage and Android userspace have yet to be validated on the tablet. A 4.14 binary module cannot be reused on 6.18. Keep vendor binaries and firmware out of this repository.

## Build

Use a separate empty output directory. The development environment uses Debian 13 x86-64, Clang and LLVM 19.1.7, GNU make, GCC, binutils, flex, bison, bc, perl, Python 3, dtc with fdtget, fdtput and fdtoverlay, libelf, libdw, libssl, zlib, zstd and pahole 1.30. Install the matching LLVM tools together on PATH. The C Binder implementation is built in. The optional Rust Binder module is disabled.

```sh
out=../out-pearl-6.18
scripts/tb-j706f/build-android17.sh "$out" full
scripts/tb-j706f/build-android17.sh "$out" verify
python3 -B scripts/tb-j706f/tests/gt7386.py "$out/tests"
python3 -B scripts/tb-j706f/tests/gt7386-pm.py "$out/tests"
python3 -B scripts/tb-j706f/tests/bq27541.py "$out/tests"
python3 -B scripts/tb-j706f/tests/adreno.py "$out/tests"
python3 -B scripts/tb-j706f/tests/pm6150.py "$out/tests"
python3 -B scripts/tb-j706f/tests/pm6150-adc.py "$out/tests"
python3 -B scripts/tb-j706f/tests/ac108.py "$out/tests"
python3 -B scripts/tb-j706f/tests/rm69380.py "$out/tests"
python3 -B scripts/tb-j706f/tests/wcn3990.py "$out/tests"
python3 -B scripts/tb-j706f/tests/usb-c.py "$out/tests"
scripts/tb-j706f/build-android17.sh "$out" vm
```

The build merges `arch/arm64/configs/gki_defconfig` with `tb-j706f.fragment`. Use `config` or `dtbs` to stop earlier. The verify step creates invalid temporary copies of the DTB to check error handling. Set JOBS for local parallelism. The virtual test uses qemu-system-aarch64 with TCG and a tiny freestanding init on the generic virt machine. It exercises a subset of Android kernel interfaces. It has no access to storage devices, no Android framework and no Qualcomm peripheral emulation.

Run `bash scripts/tb-j706f/tests/vm-runtime.sh "$out"` for two-process Binder IPC, a 32-bit hwbinder probe, DMA heap sharing, memory seals, USB ConfigFS and an allow-all BPF program on an empty test cgroup. The guest never binds a USB device controller. This checks kernel APIs without Android services or vendor user space.

For the detachable keyboard and touchpad, run `bash scripts/tb-j706f/tests/vm-cover.sh "$out"`. A signed test module simulates the two I²C HID devices, hot-plug with held keys, and suspend with transient and persistent errors. Use the synthetic report layouts by default. Do not add dumps of input reports to this repository.

For battery and USB power notifications run `bash scripts/tb-j706f/tests/vm-module.sh "$out" "$out/power-tests" --power`. The guest creates an SPMI controller, interrupts and a simulated fuel gauge. It checks the USB input path, signed gauge current, compensated remaining capacity and PM6150 ADC calibration. Host testing of the ADC optionally accepts the 4.14 kernel source via `--legacy`. The power monitor never programs voltage or charge-current limits.

For audio run `bash scripts/tb-j706f/tests/vm-audio.sh "$out"`. Only the guest loads the loopback device and virtual I²C adapters. It checks the AC108 supply and teardown sequence, four CS35L41s with a shared reset, failed transactions and bit-exact PCM. The physical audio bus is disabled pending DSP transport, protection coefficients, verified rails and board-specific routing. VM power supplies are illustrative only.

For a separate virtual USB bus, run `bash scripts/tb-j706f/tests/vm-usb.sh "$out"`. A disposable copy of dummy_hcd accepts the QEMU virt machine only. It runs in the guest with the kernel build's test signature. The host and device ends of that bus both live in guest RAM. Test payloads cross FunctionFS endpoints for adb, mtp and ptp. The test includes composite profiles with adb and exercises RNDIS and NCM control requests without configuring a network. It runs once at emulated High Speed and once at emulated SuperSpeed. No Android USB daemon, photographs or host USB devices are involved.

For an offline wireless test, run `bash scripts/tb-j706f/tests/vm-wireless.sh "$out" "$firmware" "$regdb" "$p7s"`. Supply the staged S630601 firmware directory containing qca and ath10k, and a regulatory.db with the matching upstream PKCS#7 signature. OpenSSL and the guest verify it against the kernel's shipped certificates. A virtual HCI transport checks three WCN3990 ROM variants and two intentional controller rejections. The guest also tests QMI serialization of the board data, Bluetooth management commands and nl80211 signature rejection. Firmware bytes are data for the tests and are never executed. Keep the generated module, firmware and generated headers local.

For a dynamic linker test, use `bash scripts/tb-j706f/tests/vm-bionic.sh "$out" "$apex" "$out/bionic-tests"` with the original ARM64 [AOSP compatibility APEX](https://android.googlesource.com/platform/prebuilts/runtime/+/refs/tags/android-17.0.0_r1/mainline/runtime/apex/). The test checks the pinned SHA-256. It runs ARM64 and ARMv7 processes with Android Bionic, pthreads, TLS, hwbinder and memfd. The Android ELF note on this snapshot identifies API 34 despite its presence in the Android 17 source tag. This exercises native compatibility without booting the Android framework. No APEX binary is included in the source tree.

Run `bash scripts/tb-j706f/tests/vm-sleep.sh "$out"` for three RTC alarm wakeups from suspend-to-idle. It checks the PM counters, clock continuity and the PL031 wake interrupt in QEMU. It does not test suspend-to-RAM, physical wake gestures or the tablet power controller.

For the optional storage test run `bash scripts/tb-j706f/tests/vm-storage.sh "$out"` with mke2fs, mkfs.f2fs and mkfs.erofs on PATH. It formats only fresh regular files in a private temporary directory. The VM gets a sparse initramfs, and prepares the filesystems in guest RAM. It also stacks a fresh F2FS image on dm-default-key on a fourth RAM disk. It checks fscrypt v2, key removal, encrypted readback across a remount and independently computed fs-verity digests on ext4 and F2FS. It reads a compressed EROFS fixture and checks that a write open fails. The empty F2FS fixture also compares an AES-XTS v1 control with the legacy private ICE mode 127. The separate ICE result must be inspected even when the standard storage suite passes. Do not assume a vendor-encrypted data partition will work. This does not exercise the physical UFS host, inline crypto engine, wrapped keys, Android vold or existing user data.

For device mapper and virtual storage run `bash scripts/tb-j706f/tests/vm-dm.sh "$out"` with QEMU 11.2.0, Linux memfd support, OpenSSL development files and mkfs.erofs. QEMU 10.0.13 failed to restore the emulated multi-queue controller on a full link power cycle. Two anonymous memory files back the QEMU UFS logical units. The guest tests dm-linear, two-level dm-verity including corruption rejection, and default-key with an independent AES-XTS reference. It verifies RTC wakeups and readback at both power management levels. This exercises UFSHCI on a virtual PCI device. The Qualcomm controller, QMP PHY and ICE are outside that emulation. The verify target separately checks compiled PHY table values against the single-lane Lenovo calibration.

The optional `bash scripts/tb-j706f/tests/vm-module.sh "$out"` builds a throwaway external module for QEMU. Run it only with the disposable module signing pair generated by this build. The guest rejects an unsigned copy, loads the signed copy, runs the built-in BQ27541 driver on a simulated I2C bus and unloads the test module. Three injected transfer errors in the guest log are expected. The module checks the virtual machine identity before registering the synthetic adapter. Its files are removed after the test.

An optional third argument to `vm-module.sh` selects the firmware test. Use a separate output log directory and the absolute path to a locally verified S630601 staging directory. It must contain `inventory.json` and `firmware/`. Only explicitly allowlisted files are used. The guest reads firmware and checks the Qualcomm MDT loader output against an independent layout calculation. It neither executes the firmware nor calls a secure monitor. A successful result does not confirm hardware authentication. Never commit the generated test header, initramfs, module or firmware files.

The virtual tests use a VM-specific cache overlay and require successful X.509 keyring initialization. The VMs request module signature enforcement. The production boot policy is unchanged.

With dtschema installed, run `bash scripts/tb-j706f/tests/dt-schema.sh "$out"` for a full schema check on the compiled board. The test requires both valid properties and matching compatible strings. It was tested with dtschema 2026.12.

Keep `Image.gz`, `sm7150-lenovo-tb-j706f.dtb` and the matching signed modules from the same build together. Intermediate output contains a private module signing key created by kbuild. Do not redistribute the build directory. Use `modules_install` with `INSTALL_MOD_STRIP=1` to strip before signing. A boot image, a platform ramdisk, a vendor module load list, SELinux device policy and HALs are separate porting work.

## Kernel and module versions

The regular development build is `6.18.68-android17-6-revanta-26.12.3`. The ACK branch and KMI generation come from `build.config.constants`. Only the regular kernel includes the Android release and generation before the `-revanta-YY.MM.N` suffix. Use two digits each for the year and month and a positive build number without leading zeroes.

Run `scripts/tb-j706f/revanta-version.py` to display both build names. Rebuilding leaves the version unchanged. To prepare a new build, run the script with `--next` to increment the tracked number or `--next --month YY.MM` to start a later month at 1. Selecting the current month also increments the number. Commit both updated fragments, `tb-j706f.fragment` and `tb-j706f-touch-inherit.fragment`, together.

The version helper never creates tags. RAM diagnostics stay untagged. Reserve release tags for builds that support everyday use on the tablet. Document known minor issues or limitations of optional features with the release.

Keep the v27 `tb-j706f-touch-rpmh.fragment` and v28 `tb-j706f-touch-votes.fragment` unchanged. Their build numbers, `26.12.1` and `26.12.2`, are reserved for historical verification. The verifier also accepts complete `6.18.68-android17-6-tb-j706f` builds. Use a fresh output directory to keep older builds intact. A `full` rebuild in the same directory updates the kernel and modules together. Their release strings must match even when the KMI generation stays the same.

The build uses the kernel's stable DWARF symbol versioning mode. KUnit stays modular to preserve type layout, with no test suites, automatic execution or debug controls enabled. Only matching modules from this build are supported. The project does not assert GKI compatibility.

`verify` checks the version, symbol owner, symbol CRC and load dependencies of each module. To check signed output after Kbuild module installation, run `python3 -B scripts/tb-j706f/tests/module-abi.py "$out" --installed "$modules"` on the local release directory after removing build and source symlinks. This verifies the stripped body and detached CMS for every module against the build certificate. The kernel enforces verification even without a boot argument.

## Native ROW handoff

The board configuration embeds the independently built Linux DTB. For the original 6 GiB tablet, the ROW bootloader must select the original base and apply its own overlay first. The early handoff checks identity, CPU affinities, interrupt/timer wiring, RAM, kernel and initrd bounds and the coverage of every fixed reservation. It retains only the two memory banks, FDT reservation map and bounded boot arguments, ramdisk boundaries and random seeds. Downstream devices and Android fstab nodes are never grafted onto the native tree. Unallocated downstream DMA pools are not fixed reservations. Linux drivers must manage their own allocations. Native Linux DTs and the virt test have separate entry paths.

The VM test also wraps a temporary copy of the full ARM64 kernel with a single branch over alignment padding. The inner EFI image stays intact. The test checks eight virtual CPUs and an early firmware reset for a fake ROW identity with an incompatible RAM map. The temporary payload is removed when the VM stops. No full Android boot image is created.

The host test requires an original merged ROW DTB and libfdt. It models bootloader fixups and checks three accepted and 92 invalid inputs. One case uses the observed argument size with all private values omitted. The original firmware must select the RM69380 EDO command-mode display exactly once. The source DTB also lists a different panel. For example, from the kernel tree run `bash scripts/tb-j706f/tests/row-handoff.sh "$merged" "$out/arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb" "$out/tests"`. A real boot still needs a correctly aligned loader image and an independently reviewed Android ramdisk. The firmware can stop before reset becomes available. Do not use this full kernel as the RAM diagnostic.

## Scope

- PM6150 and PM6150L, RPMh, CPU frequency, thermal sensors, power/volume keys, SM7150 interconnects and UFS are described by the board tree. The clock table stops at 200 MHz. The removable slot is limited to 25 MHz pending BH201 support. USB starts in high-speed peripheral mode with Lenovo QUSB2 v2 tuning. The SM7150 combo PHY is described but disabled pending external redriver and Type-C orientation validation. The tests compare 17 final USB2 register values and 109 USB3 entries, including the tables in the compiled ARM64 object. Equal settings do not establish analog signal quality, reset sequencing or link speed.
- The CPU frequency tables match the observed ROW operating points up to 1804.8 and 2208 MHz. The board checks cover the two GENI DMA providers and their SMMU links, 25 thermal sensor connections, CPU cooling maps and two PMIC temperature alarms. These are wiring checks. Actual throttling and alarm handling require a hardware test.
- The external TI BQ27541 on SE9 reports battery measurements. The pack retains its factory calibration. DT-based data memory updates are disabled. The bus is also shared with charging hardware, which this board description leaves unbound. The PM6150 input monitor reads USB presence, DCDC path and BC1.2 state. It does not control charging, USB-PD, host mode or the VBUS regulator. The board also exposes three temperature channels via IIO hwmon. Measurement and charge policy remain separate. Protection requires further hardware validation.
- The EDO RM69380 command-mode panel uses two 4-lane links, 2560 by 1600 at 60 Hz. Panel reset, supplies and commands come from the J706F hardware description. The panel0-backlight interface scales the stock 0–255 range to DCS levels 0–2047. It reports the last successfully applied request and sends no brightness commands while the panel is unprepared. The host test simulates both supplies and the DSI transfer callback. The display clocks still require physical validation. The GT7386 I2C input driver checks the controller identity and parses finger and stylus reports. It uses the controller's resident firmware. The optional double-tap wake path follows the display panel and system sleep state. It defaults to disabled. Android needs to set the I2C device's standard power/wakeup policy. No raw register or firmware write interface is exposed. The wake path requires physical confirmation on this firmware.
- The SE3 WCN3990 Bluetooth UART and SNoC Wi-Fi share three of the six mapped radio supplies. The radio paths and the six rails are disabled pending hardware and firmware-service tests. The Wi-Fi region uses the complete fixed 1.5 MiB reservation.
- USB uses the peripheral-only High Speed path by default. The PM6150 sink orientation monitor, NB7VPQ904M and combo PHY remain disabled as a group. Their graph and mock tests have no authority to enable VBUS, PD or source mode. Device-specific USB equalization is supplied in physical channel order. DisplayPort routing and physical SuperSpeed operation still require validation.
- The GPU and remote processors remain disabled pending firmware and memory validation. The board-specific GPU entry selects the A618 GMU and A630 SQE and requires both a known speed bin and successful ZAP initialization. An unreadable fuse must never select the fastest table. The GPU, GMU and dedicated SMMU are kept off together until hardware validation. Keep the signed a615_zap.mdt and its segments together under the board firmware path, from the same firmware revision as the tablet. Wireless modules alone do not provide working wireless service. Audio, cameras, secure biometric services, cover, charging control, hardware acceleration and suspend/wake require further integration. Never assume a successful compile establishes safe operation.

## Provenance

The original import used [android17-6.18 at 1be461761da4](https://android.googlesource.com/kernel/common/+/1be461761da457d16820699659fafe732a29d549), version 6.18.39, Git tree `1016c0df801c520cb0d176d66c5bf6107a7ad542`. Two upstream self-test key fixtures in tools/testing/selftests (sgx/sign_key.pem and net/ovpn/data64.key) are excluded from the published import. The unrelated SGX and OpenVPN tests require their original fixtures.

The 6.18.68 update combines [Android 17 LTS at 32ad3c73f569](https://android.googlesource.com/kernel/common/+/32ad3c73f56946fe24e5d5c8a52c197b171d0692)
with [Android 17 common at af886cd3b23b](https://android.googlesource.com/kernel/common/+/af886cd3b23be3b19c732d788e40124fb196c29d).
Their common ancestor is `2a63a1e253280a01723b43cf53c0a982dd1b8dce`.
The merge preserves the common branch's KMI generation and the tablet changes.
Rebuild all modules with the updated kernel. The board configuration explicitly
keeps kernel TLS disabled. The source also carries the stable
[CVE-2026-145930 fix](https://git.kernel.org/stable/c/77c9d3270972304ee0b961fd1f83a99b53999b2c).
This source update alone does not establish an Android security patch level.

The SM7150 additions are adapted from the [SM7150 upstreaming series](https://lists.infradead.org/pipermail/linux-phy/2025-April/021732.html) and [SM7150 Linux 6.18](https://github.com/sm7150-mainline/linux/tree/118ba47d5ce714f3ce37d3f3857f4ba28f86cc1f). The SM7150 compatibility entries are based on the binding changes in that series. The UFS selector also covers SM7150 and the IPA state entries explicitly describe two-cell specifiers. The SoC description is based on commit `1246f14197de06973bf10846a31f7b43a5cdeb1d`. The board port uses the manufacturer's SDMMAGPIEP IDP sources in the preserved [Android 12 tree](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/00332e9062a5e18049705e169a0a7d6d7620ae027c8d645c992a777452e46879/arch/arm64/boot/dts/qcom), specifically the display, pinctrl, regulator and USB definitions. The stock firmware was used for comparison. No binary firmware is included.
