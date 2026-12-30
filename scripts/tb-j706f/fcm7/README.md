# FCM 7 kernel profile for TB-J706F

This opt-in profile targets the LineageOS 24.0
[kernel_config_t_4.14](https://github.com/LineageOS/android_kernel_configs/tree/200b3987b78fc25015bf826b281f0c3851daf146/t/android-4.14)
rules. The pinned minimum LTS release is 4.14.336. The comparison covers
the common configuration and groups selected by the actual ARM64 build.
Keep the ROW vendor manifest and shipping API unchanged. System and vendor
compatibility, checkvintf, VTS and application behavior require a separate
ROM qualification.

## Build and compare

Use the existing [development toolchain](../README.md) on the build VM.
Point `base` at the pinned `t/android-4.14` directory containing the two
unmodified input files. The comparator checks both SHA-256 digests before
evaluating any condition. Set the Revanta version variables as described
in [PHASE2.md](../PHASE2.md).

```sh
kit=scripts/tb-j706f
out="$build/out-wlan-builtin"
export A17_STAGE=fcm7 BOOT_AUDIT=y WLAN_MODE=y
"$kit/build.sh" --a17 "$build" full
"$kit/build.sh" --a17 "$build" verify
python3 -B "$kit/fcm7/matrix.py" "$base" "$out/.config"
python3 -B "$kit/fcm7/cfi/verify.py" "$out"
```

For a detached configuration add `--release` with the built kernel release.
The matrix checker exits 1 on a difference and 2 on invalid input. Use
`check-tool-profiles.sh` to exercise the tool selection in a disposable
output directory. It uses the kernel tree containing the script unless
you pass another source root as its first argument. Set `TOOLCHAIN_ROOT`
to the prepared tools directory or put AOSP `clang.real`, LLD and the
cross tools on `PATH`. A revision such as `CLANG_TOOLCHAIN=clang-r416183b`
requires `TOOLCHAIN_ROOT`. To select a directory directly, set `CLANG_DIR`
to an absolute path or a relative path such as `./my-clang`.

Clang, its integrated assembler and LLD are probed by Kbuild. Use a matching
llvm-ar and llvm-nm. The ARM64 path enables ThinLTO and enforced cross-DSO
CFI. x18 is reserved for the shadow call stack. The ELF checker inspects
emitted code, CFI entry points, stack bounds and compiler commands. This
4.14 architecture restricts module placement to the randomized range near
the kernel with LTO and disables function graph tracing with SCS. Keep
kernel base randomization and strict kernel/module W^X enabled.
For the ROW boot layout, use `-Os` and the existing ThinLTO import limit
at the vmlinux.o link. Only duplicate CFI type labels that share an
address with a jump-table entry are omitted from embedded kallsyms.
The full ELF and System.map retain those labels. Other
profiles retain the legacy assembler, linker and kernel LMK defaults.

Both fcm7 driver profiles require SHA-512 module signatures. Package the
modules from the same build as the kernel. The FUSE daemon negotiates
passthrough during INIT and assigns a backing file per OPEN or CREATE.
Asynchronous requests keep a reference to the lower file through completion.
NOWAIT requires support from the lower filesystem.
The profile also builds the WireGuard driver into the kernel.

The arm64 and compat syscall tables expose `openat2` and `epoll_pwait2`.
`statx` reports the mount ID and mount-root attribute. Binder adds freeze
notifications, extended errors and one-way spam reporting. Binder defers
descriptor installation until delivery so a frozen receiver can coalesce
matching one-way updates containing individual descriptors and arrays.
SELinux policies that opt into the `memfd_class` capability can distinguish
`memfd_file` objects. Legacy policies retain their existing file labels.

## Instrumentation and guest checks

Use the [extended BPF setup](../lineage24/README.md) first. Install secilc
in addition to the ARM64 guest prerequisites. Run with the verified kernel
extracted from the RAM image. The guest uses a synthetic ramdisk and a
minimal, enforcing test policy. Never deploy either to the tablet.

```sh
export J706F_FCM7=y J706F_BPF_OBJECTS="$BPF_BUILD/objects"
bash "$kit/virt/check.sh" "$out/arch/arm64/boot/Image"
bash "$kit/virt/check-fs22.sh" "$out/arch/arm64/boot/Image"
```

The core guest runs the native arm64 tests and a static ARM32 executable
built with the same NDK. The latter checks openat2 structure sizes and
epoll_pwait2 time64 padding, timeout validation and signal mask size.
The guest then loads a version 33 policy and checks the named memfd and
userfaultfd transitions. The filesystem guest needs erofs-utils 1.8 or
newer with LZ4 and Zstd, and f2fs-tools with compression and casefold
support. It uses a disposable F2FS image for IncFS v2, fs-verity and
FUSE passthrough AIO and NOWAIT tests.

The core suite exercises a pair of WireGuard interfaces inside the guest.
It checks both peer handshakes and bidirectional payload delivery. Binder
stress freezes the receiver for 32 rounds and checks coalescing, descriptor
contents, queue drainage and descriptor counts. A timed freeze of a
synchronous caller must wait for the reply and finish before the timeout.
The memory test runs 64 iterations each of UFFDIO_MOVE, UFFDIO_CONTINUE
and MREMAP_DONTUNMAP.
The separate two-page MOVE test checks partial completion at a source
hole, retry with ALLOW_SRC_HOLES and DONTWAKE, then a real page move into
the skipped destination. A missing-page reader must stay blocked after
MOVE with DONTWAKE and see the full page after UFFDIO_WAKE.

For a locking audit, build a separate kernel with the toolchain and
release variables above. Run the two guest commands in the same shell
after selecting this output.

```sh
export A17_STAGE=fcm7 DT_PROFILE=row BOOT_AUDIT=y LOCKDEP_TEST=y
export WLAN_MODE=y AUDIO_MODE=y AMP_MODE=y AUDIO_DIAG=n CFI_PERMISSIVE=n
"$kit/build.sh" --a17 "$build" full
out="$build/out-lockdep"
export J706F_LOCKDEP=y J706F_HEADLESS=n
```

Both guests require live lock validation at entry and exit. The core
guest also stresses concurrent PSI trigger teardown and reopening.
Keep the diagnostic kernel and its modules separate from device builds.

To check a [modular kernel](../PHASE4.md), use a clean shell with the
same guest prerequisites. Set `J706F_HEADLESS=y`, `J706F_LOCKDEP=n` and
`out="$build/out-wlan-module"` before running the two guest commands.
This mode reads the guest console from RAM through ramoops. It checks
remapped data and KFENCE initialization. The page-table and allocation
counters require the audit build. Run the module load test separately.

For the signed module test use an external job directory containing
`Image` (byte-identical to the output above), `passed` (the kernel release)
and `stage/lib/modules` from modules_install. Verify every module signature
and vermagic first. With the same NDK run
`bash "$kit/fcm7/cfi/check.sh" "$PWD" "$out" "$job"`.
The disposable guest checks SCS memory accounting and loads, calls and
unloads the matching signed header module twice.

## Implementation boundaries

* [KFENCE](https://github.com/LineageOS/android_kernel_google_msm-4.14/tree/aa1404d9ef7e276c27da819136126082379643c1/mm/kfence)
  guards sampled allocations using 4 KiB page mappings. The pool uses
  2 MiB plus metadata and page tables. The default interval is 100 ms
  for 255 object slots. The diagnostic profile exposes allocation, free
  and bug counts only. The test samples ordinary file operations.
* [mremap](https://github.com/LineageOS/android_kernel_google_msm-4.14/blob/aa1404d9ef7e276c27da819136126082379643c1/mm/mremap.c)
  reuses PMD and PUD tables for aligned 2 MiB and 1 GiB moves. The guest
  observes event deltas, copied data, shared backing and COW. Keep the
  leaf path for tracked PTEs and shared address spaces with speculative
  page faults. ARM64 with 39-bit VA folds the PUD into the PGD.
* [userfaultfd](https://docs.kernel.org/admin-guide/mm/userfaultfd.html#creating-a-userfaultfd)
  retains SELinux checks and defaults to restricting full-fault handling.
  Unprivileged callers with an appropriate policy can request
  UFFD_USER_MODE_ONLY. The guest tests anonymous missing pages, copy and
  zero page operations. Shared-memory minor faults use `UFFDIO_CONTINUE`.
  `MREMAP_DONTUNMAP` preserves the source mapping for subsequent faults.
  The profile enables `CONFIG_USERFAULTFD_MOVE` for anonymous base pages.
  Pair this kernel with the [Revanta ART probe](../lineage24/art/j706f-uffd-move.patch)
  on Android 17. The upstream collector assumes a Linux 6.x kernel
  when the MOVE flag is active.
* The fcm7 profile uses userspace
  [lmkd](https://android.googlesource.com/platform/system/memory/lmkd/+/refs/tags/android-11.0.0_r1/lmkd.cpp)
  with PSI and memory cgroups available. The pressure test runs only in a
  bounded guest child. Check the selected monitor and service continuity
  on the actual ROM. Do not induce low-memory kills on the tablet.
