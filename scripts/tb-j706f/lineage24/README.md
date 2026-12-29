# Android 17 BPF on TB-J706F

This is a source integration for the **J706F ARM64 ROW** development
profile. It keeps the actual kernel release. The Android checkout and
generated APEX are separate from this kernel tree.

The [Apache License 2.0](LICENSE) applies to files marked Apache-2.0.
Other files retain their own license terms.

## Reproduce the source integration

Use these specific LineageOS 24.0 sources.

| Component | Revision and scope |
|---|---|
| [Connectivity](https://github.com/LineageOS/android_packages_modules_Connectivity/tree/7c04d866538e6f689823b769fb5c1e614ca0e295) | `7c04d866538e` for NetBpfLoad, BpfHandler, netd and offload |
| [system/bpf](https://github.com/LineageOS/android_system_bpf/tree/1787201ef62581ee5532fdb1e5b0cbc3fb137dab) | `1787201ef625` for the unmodified platform loader and required userdebug test |
| [msm-4.14](https://github.com/LineageOS/android_kernel_google_msm-4.14/tree/aa1404d9ef7e276c27da819136126082379643c1/kernel/bpf) | `aa1404d9ef7e` for the BPF core, JIT, tracing and network hooks adapted in this kernel |

From a clean Android tree set `KERNEL` to this checkout's absolute path.
Use a clean Connectivity checkout for the check and apply steps. The two
patches in this folder affect that project only.

```sh
kit="$KERNEL/scripts/tb-j706f/lineage24"
conn="$PWD/packages/modules/Connectivity"
export SYSTEM_BPF="$PWD/system/bpf"
python3 -B "$kit/platform/check_source.py" --sources "$SYSTEM_BPF" --properties device/lenovo/J706F
"$kit/integrate.sh" "$conn" --check
"$kit/integrate.sh" "$conn" --apply
```

Include `BoardConfigBpf.mk` from the J706F BoardConfig using its
Android-tree-relative path. Alternatively use the single product setting
in [LOADER.md](connectivity/LOADER.md). Select the source Tethering APEX
for this product and build `m com.android.tethering` after lunch.
Inspect the generated Soong variables and the APEX contents as documented
there. Keep the loader, handler and both dedicated objects together on
updates and rollback. Other products retain the standard loader branch.

## Validate on the build VM

Use an external empty directory for `BPF_BUILD`. Install Clang and LLVM
with the BPF backend, libbpf development headers, a C++20 compiler and
the [ARM64 guest prerequisites](../PHASE2.md). Set `NDK` to NDK r25c.
The standalone checks cache hash-pinned header inputs under the output
directory. Set `build` to the output root used by `build.sh`.

```sh
export NDK CLANG=clang-18 BPF_CLANG=clang-18
"$kit/build-tests.sh" "$conn" "$BPF_BUILD" "$SYSTEM_BPF"
export J706F_BPF_OBJECTS="$BPF_BUILD/objects"
"$kit/../virt/check.sh" "$build/out-wlan-builtin/arch/arm64/boot/Image"
```

The extended run checks BTF, socket storage, additional cgroup hooks and
the platform ring-buffer object. It relocates programs from the two
Connectivity objects, loads maps and programs, queries attached IDs,
exercises loopback traffic and detaches the programs. Run this only on
the disposable guest. Omitting `J706F_BPF_OBJECTS` runs the basic guest
suite. Never use the synthetic initramfs on a tablet.

The standalone checks use a test loader and compile individual C++
translation units. Qualify Android init, SELinux, the shipped APEX, netd
restart, tethering over physical links and OTA separately on Android 17.
Stock Android 11 RAM boots cover hardware regressions only.

## Kernel boundary

BTF supports userspace type data through VAR and DATASEC. This profile
does not provide vmlinux BTF, sleepable programs, trampolines, struct_ops,
AF_XDP or hardware offload. The existing 4.14 privilege model, LSM checks
and ROW unprivileged BPF policy apply. Native and compat socket option
hooks share the same policy. For an option with a nonempty replacement
buffer, only SOL_SOCKET accepts a kernel buffer on this branch. Protocols
with a userspace-only setter return EOPNOTSUPP. Keep the ROW configuration
for this integration. Alternate stream parser and sockmap configurations
are outside this build profile.
