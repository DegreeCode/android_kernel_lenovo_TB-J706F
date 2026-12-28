# Pearl compatibility profiles

These are kernel development profiles for TB-J706F ROW. They do not build
an Android system, change the reported kernel version for BPF, or replace
a VINTF or SELinux policy. Keep the stock ROW defconfig as the starting
point. Build on the existing Colab VM with the toolchain in [README](README.md).

```sh
export A17_STAGE=core BOOT_AUDIT=y WLAN_MODE=y
scripts/tb-j706f/build.sh --a17 "$build" full
scripts/tb-j706f/build.sh --a17 "$build" verify
python3 scripts/tb-j706f/ramboot.py "$build" "$stock_boot" "$new_private_image" --stage "$A17_STAGE"
```

Set REVANTA_YEAR, REVANTA_MONTH and REVANTA_BUILD before invoking the
script. The new RAM image includes the stock ramdisk. Never flash or publish
it. Build the module profile separately. Use only matching modules.

| A17_STAGE | Added options verified by a17.py |
|---|---|
| row | Existing WLAN, audio and amplifier checks only |
| net | Traffic control and XFRM migration with BPF query and address hooks |
| core | net plus cgroup, PSI, DMA heaps, ION, BinderFS, SELinux, EROFS, F2FS compression, Unicode casefold, FBE and verity |
| [fcm7](fcm7/README.md) | core plus LLVM, CFI, shadow call stacks, page-table moves, KFENCE, userfaultfd, FUSE passthrough, WireGuard, module signature enforcement and userspace LMK |

The stage controls Kconfig selection and minimum verification. Shared
kernel sources, including cgroup and policy parsing, change across
commits. Reproduce an old baseline with its original Git tree. The VM and
the tablet can boot the same core Image when BOOT_AUDIT is enabled.
The board continues to use its original UART and device trees.

## Regression evidence

BOOT_AUDIT is opt-in. It sets a 2 MiB printk ring for development. A
deferrable reader reports only marker presence at /sys/kernel/pearl_boot.
It checks record sequence continuity and samples until 900 seconds of
uptime. Sampling can be delayed while suspended. The banner and
sample_60, sample_180 and sample_300 entries indicate coverage. A missing
banner, an incomplete entry or a missing sample prevents a clean verdict.
Treat warning, oops, refcount, panic and bug as failures. A site entry
contains a checksum of the reporting function and an optional source
line to match against the build symbols. It does not expose the full log.
An unobserved reset still requires independent recovery evidence.

Build compat-probe.c with Android NDK r25c for API 30. On an authorized
test device, use the normal shell domain and remove the temporary binary
afterwards. Check each JSON status. Permission denials and inapplicable
root-cgroup checks are not passes. Do not remount a filesystem, lower
Enforcing or grant capabilities to the shell for diagnostics.

The optional [virt test](virt/check.sh) uses only disposable RAM and a
synthetic EROFS payload. It requires an Android NDK, GCC, erofs-utils,
Python 3 and QEMU system ARM on the build VM. Pass the path to the
verified uncompressed Image in the built-in output directory.

```sh
export NDK=/content/ndkfull/android-ndk-r25c
scripts/tb-j706f/virt/check.sh "$build/out-wlan-builtin/arch/arm64/boot/Image"
```

The guest runs without a network interface beyond loopback. It exercises
the BPF query and address hook ABI, freezer transitions, heap allocation
and a read-only compressed mount. Android HAL, APEX and user-space
policy validation require the actual ROM. Do not boot the guest ramdisk
on a tablet.

## Sources and scope

* BPF draws on [Linux cgroup queries](https://github.com/torvalds/linux/commit/468e2f64d220fe2dc11caa2bcb9b3a1e50fc7321)
  and the LineageOS 4.14 [address hooks](https://github.com/LineageOS/android_kernel_google_msm-4.14/commit/1f796f96ae7a90b1966f7a0878af4f258ada5cf0)
  and [program map permissions](https://github.com/LineageOS/android_kernel_google_msm-4.14/commit/9532589a64385e8af540ad31fdedad58684e0dd0).
  The [Android 17 BPF integration](lineage24/README.md) adds the
  LineageOS 4.14 BPF core, BTF, ring buffers, socket storage, cgroup
  hooks and the corresponding Connectivity source patches. Enable the
  extended guest suite with `J706F_BPF_OBJECTS`. Plain ARRAY
  maps implement [mmapable values](https://github.com/LineageOS/android_kernel_google_msm-4.14/commit/b57b66b87a4341404c1f44463eba7c171610d748)
  with page-separated metadata and a shared file lifetime.
* The cgroup v2 freezer follows [Linux](https://github.com/torvalds/linux/commit/76f969e8948d82e78e1bc4beb6b9465908e74873),
  the [SM6125 backport](https://github.com/LineageOS/android_kernel_xiaomi_sm6125/commit/3a42bdce1db0a51181df85471f2e3e450a82b520)
  and [stable fixes](https://github.com/gregkh/linux/blob/013075f5de70b3c9e3d12bd3fd15e18faad91552/kernel/cgroup/freezer.c).
  The legacy freezer and LMK remain available for ROW. The non-root
  memory controller accepts bytes and optional per-request swappiness
  from 0 through 200 for [proactive reclaim](https://github.com/torvalds/linux/commit/68a1436bde00b40327efe27926076b53088775a3).
  It never changes the global swappiness value.
* DMA heaps adapt [the Linux core](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma-buf/dma-heap.c),
  [page helpers](https://github.com/torvalds/linux/blob/2c85ebc57b3e1817b6ce1a6b703928e113a90442/drivers/dma-buf/heaps/heap-helpers.c)
  and [Android CMA](https://android.googlesource.com/kernel/common/+/250657e3e4fa0189d0ebf710093551ba4a1ea9c1/drivers/dma-buf/heaps/cma_heap.c).
  Only system pages and the default CMA area are exposed. Retain ION.
* Policy format 32 adds GLBLUB and 33 adds compressed filename transitions
  as in [Linux v6.12](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/security/selinux/ss/policydb.c).
  Secure anonymous inode handling follows [the LSM interface](https://github.com/torvalds/linux/commit/215b674b84dd052098fe6389e32a5afaff8b4d56)
  and [UFFD](https://github.com/torvalds/linux/commit/b537900f1598b67bcb8acac20da73c6e26ebbf99).
  USERFAULTFD is selected only in the fcm7 profile. A matching policy
  remains necessary to grant access.
* Read-only EROFS combines [SM6150](https://github.com/LineageOS/android_kernel_xiaomi_sm6150/tree/e03e5ba22586be70673afb5d3c3f70510524e658/fs/erofs),
  [Android common](https://android.googlesource.com/kernel/common/+/1a83dacb829f807df81b2883709da2005a4d72e5/fs/erofs/)
  and [Linux LZ4](https://github.com/torvalds/linux/blob/830b3c68c1fb1e9176028d02ef86f3cf76aa2476/lib/lz4/lz4_decompress.c).
  The [Zstd decoder](../../fs/erofs/decompressor_zstd.c) reads format 0
  frames with a window of up to 1 MiB. Use 4 KiB blocks, LZ4 or Zstd,
  and a single block device. The reader supports packed fragments,
  inline compressed tails and chunked files.
* Incremental FS v2 supports per-UID read timeouts, mapped files, block
  counts and Zstd data blocks. Run [the filesystem suite](virt/check-fs22.sh)
  on an ARM64 guest with disposable images and a writable F2FS volume.
* F2FS supports LZO, LZ4 and Zstd on volumes with the compression feature.
  UTF-8 case folding requires the casefold superblock feature and the
  directory flag. Enabling the kernel options preserves existing ROW
  volume formats and directory settings.


The core profile also enables the existing HID drivers required by the
LineageOS FCM 7 configuration. The [KGSL memory event](https://android.googlesource.com/kernel/msm/+/1c239c67a9ffe724b410a06918c61b829a9c8304/drivers/gpu/msm/kgsl_device.h#1080)
tracks object commit and release. Imported pages shared across processes
are counted once globally when KGSL can allocate its alias record.

A virtual guest lacks Qualcomm socinfo shared memory. The harness enables
virtualization extensions for the ARM firmware interface and reports the
missing SoC identifier separately. All warning sites on real hardware
must be investigated. A zero userspace exit code alone cannot certify
DMA mappings. Check the kernel log for page accounting errors as well.
