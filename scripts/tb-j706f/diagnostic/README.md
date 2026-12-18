# TB-J706F Wi-Fi RAM diagnostic

This is a one-shot bring-up test for the 6 GiB ROW SDMMAGPIEP board with
MSM ID 366 and board ID 34. It is separate from the Android 17 system
kernel. It has no Android, shell, ADB, display, storage, network or audio
drivers. It intentionally has no kernel charger or thermal management.
Use only in a controlled, attended setup with a recovery plan. Do not
flash the result. Hardware boot and automatic reset are unverified.

## Build and check

Use an empty output directory with an ARM64 LLVM toolchain, host GCC,
Python 3 and QEMU 10. The kernel build uses the in-tree UAPI headers.

```sh
out=../out-ramdiag
diag=scripts/tb-j706f/diagnostic
bash "$diag/build.sh" "$out"
python3 -B "$diag/test-vm.py" "$out/arch/arm64/boot/Image.gz" \
    "$out/diag.cpio" "$out/vm"
```

Keep the diagnostic output separate. Normal builds have
CONFIG_TB_J706F_RAM_DIAG disabled. A dedicated configuration removes the
block layer and loadable modules, forces a fixed command line and uses the
embedded initramfs even when an external ramdisk is present. The four
entries are dev, console, kmsg and a static init. PID 1 never calls mount.
It checks its identity, the kernel release, RAM and the monotonic timer,
then requests a normal restart. The original OS may subsequently mount
its usual filesystems.

## Handoff

Firmware must select a matching Lenovo base DTB and apply its ROW overlay.
Never apply a downstream overlay to the new SM7150 Linux board tree.
The diagnostic filters the incoming FDT before Linux scans memory or
enumerates devices. It verifies the model, CPU, memory, interrupt, timer,
PSCI and console layout. It replaces the tree with a minimal built-in
description, retaining reserve map entries and a bounded RNG seed.
The QEMU path has distinct checks, addresses, serial output and PSCI
conduit. The native test exercises the tablet path with a merged DTB and
the firmware-provided identity and memory fields modeled separately.

No matching tree means no normal boot path. The early rejection path
attempts a firmware reset if a supported PSCI conduit is present.
A software timer requests an emergency restart ten seconds after its
core initcall. The kernel panic timeout is three seconds. None of these
can recover a hang before their prerequisites are available.

The only diagnostic output on the tablet is the existing 256 KiB
ramoops console window at 0xfff40000. This can replace its previous log.
Read only the J706F-DIAG-v1 markers from console-ramoops-0 on the next
normal boot. PASS-RESTART records the request, not proof of a successful
return. A missing marker is inconclusive. Do not infer a successful boot
from a dark screen or a USB disconnect.
