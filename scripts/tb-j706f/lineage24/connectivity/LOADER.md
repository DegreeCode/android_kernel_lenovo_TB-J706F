# J706F Connectivity backport for LineageOS 24.0

Target [Connectivity source](https://github.com/LineageOS/android_packages_modules_Connectivity/tree/7c04d866538e6f689823b769fb5c1e614ca0e295)
at commit `7c04d866538e6f689823b769fb5c1e614ca0e295`. Use the companion
`j706f-objects.patch` on the same source. Keep the platform BPF loader and its
mandatory userdebug ring-buffer test. Build the source Tethering APEX so the
patched programs, loader and libnetd_updatable ship as a unit. Do not ship
the shape test, test headers, raw build inputs or host tools.

## Opt-in

Add `$(call soong_config_set_bool,j706f,bpf_backport,true)` only to the
J706F `BoardConfig.mk`. The [Lineage build macro](https://github.com/LineageOS/android_build/blob/90d006387398ae6899145e6531a304500cfa0f70/core/config.mk#L330-L341)
creates the namespace and variable. Check the generated
[Soong variables](https://github.com/LineageOS/android_build/blob/90d006387398ae6899145e6531a304500cfa0f70/core/soong_config.mk#L259-L277)
for `VendorVars.j706f.bpf_backport` equal to `"true"` and
`VendorVarTypes.j706f.bpf_backport` equal to `"bool"`. The C++ defaults and APEX additions use this same
variable. The selection requires an ARM64 process on an aarch64 kernel with
4 KiB pages, `ro.product.device=J706F`, released API 37.0 (`3700`), and an
actual release such as `4.14.357-revanta.2026.12.13` (ROM) or
`4.14.357.revanta.2026.12.13` (legacy), including later 4.14 patch levels.
The year, month and build suffix are parsed at runtime. A nonempty kernel
override disqualifies the path. Other devices and versions use the standard
loader and handler checks. The opt-in C++ code derives its
kernel version from uname and removes the compile-time SDK assumption that
would make old kernels appear new enough.

1. Validate the candidate inputs with `sha256sum --check` on
   `j706f-loader.sha256` and the object patch's input checksum file. Run
   each command from the unmodified Connectivity checkout.
2. Apply both patches with `git apply --check` followed by `git apply`.
   Neither patch depends on an order relative to the other.
3. Build `com.android.tethering` from source with the matching product
   configuration. Confirm that no prebuilt mainline contribution takes
   precedence. Inspect the packaged APEX. The two dedicated objects retain the upstream
   map owners, SELinux contexts and pin locations. The loader preflights
   the 35 maps and 19 programs of netd, and 9 maps and 8 programs of offload
   before publishing pins. Missing, optional, duplicate, wrongly typed,
   out-of-profile and unexpected entries are fatal. The original CLAT,
   test and DSCP objects continue through their upstream paths.
4. The loader requires ordinary BTF loading, explicit egress attachment
   type, map flags and types including mmap, SK_STORAGE, RINGBUF and
   DEVMAP_HASH. To catch libbpf map recreation without type metadata, both
   loaders read back the kernel BTF object ID and each typed map's BTF ID
   and key/value type IDs before pinning. The 32 netd maps include socket
   storage and both lock-test maps. Eight offload maps use raw BTF IDs.
   Three ring buffers and the offload DEVMAP_HASH lack typed K/V pairs and
   are checked by map shape and flags. The dedicated raw loader does not
   retry with stripped function linkage. The original JIT validation,
   memory limits, UID and
   SELinux rules, error paths and init reboot policy remain in force.
   The handler requires the loader's completion marker and verifies the
   pinned program ID against each of the 14 actual cgroup attachments.
   It retains the drop-reason, lock, UID, and loopback checks.

The API 37 path requires root and the platform netbpfload init script.
The legacy non-root early-success path cannot create the completion marker
for this profile. A marker certifies the network stage only. Platform
loader completion and netd attachments must be checked separately. The
[LineageOS netd policy](https://github.com/LineageOS/android_system_sepolicy/blob/50f04a0f2c10954c74fb4df1947db338332430d8/private/netd.te#L9-L17)
already permits search of the shared directory and program use. This
patch adds no SELinux rule or capability.

## Tests

The portable C++20 contract test accepts the patched Connectivity source root.
Run on the build VM. The optional ELF comparison consumes both dedicated
BPF objects and the companion object checker's module path.

```sh
sh contract-test.sh "$CONNECTIVITY"
python3 -B verify-loader.py "$CONNECTIVITY" "$CHECK_ELF" --objects "$BPF_OUT"
```

For the standalone NDK compile check, keep downloaded headers in a build
directory. `cpp/fetch-headers.py` verifies the SHA-256 of each dependency.
Use NDK r25c and an ARM64 API 31 target. This exercises each complete C++
translation unit with the product flag enabled and disabled. The one generated
aconfig header used only in compile-time assertions is modeled with both
constant values. This does not test Soong, Android linking or APEX installation.

```sh
python3 -B cpp/fetch-headers.py "$BUILD_DIR/j706f-headers"
NDK="$NDK_ROOT" bash cpp/check-wrappers.sh "$CONNECTIVITY" "$BUILD_DIR/j706f-headers"
```

End-to-end qualification needs the generated source APEX, the platform's
actual init ordering, SELinux policy, real kernel and Android 17 userspace.
Verify netd restarts, all required attachment IDs, socket tag cleanup, UID
allow and deny decisions, local network restrictions, traffic counters,
tethering, and the platform ring-buffer test. Check both missing-program
and rejected-map failures on disposable builds. Validate APEX updates and
rollback together. Standard MTS version requirements remain unchanged.
