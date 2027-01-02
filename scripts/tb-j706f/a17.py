# SPDX-License-Identifier: GPL-2.0-only
"""Verify incremental Android compatibility features independently of ROW."""
import re

NETWORK = """
BPF_SYSCALL BPF_JIT BPF_JIT_ALWAYS_ON CGROUP_BPF NET_CLS_BPF NET_ACT_BPF
NET_CLS_MATCHALL NET_ACT_POLICE NET_SCH_TBF XFRM_MIGRATE NETFILTER_XT_MATCH_BPF
""".split()
NET_SYMBOLS = """
cls_mall_init bpf_init_module police_init_module tbf_module_init
__cgroup_bpf_query __cgroup_bpf_run_filter_sock_addr
__cgroup_bpf_run_filter_getsockopt __cgroup_bpf_run_filter_setsockopt
btf_new_fd btf_get_fd_by_id btf_get_info_by_fd bpf_prog_test_run_skb
bpf_ringbuf_reserve bpf_ringbuf_submit bpf_ringbuf_discard bpf_ringbuf_output
bpf_ringbuf_query bpf_sk_storage_clone bpf_sk_storage_free
""".split()


CORE = """
CGROUPS CGROUP_FREEZER MEMCG BLK_CGROUP CGROUP_SCHED PSI
DMA_SHARED_BUFFER CMA DMA_CMA ION DMABUF_HEAPS DMABUF_HEAPS_SYSTEM DMABUF_HEAPS_CMA
SECURITY_SELINUX ANDROID_BINDER_IPC ANDROID_BINDERFS
F2FS_FS F2FS_FS_ENCRYPTION FS_ENCRYPTION_INLINE_CRYPT BLK_INLINE_ENCRYPTION
F2FS_FS_COMPRESSION F2FS_FS_LZO F2FS_FS_LZ4 F2FS_FS_ZSTD UNICODE
FS_VERITY FS_VERITY_BUILTIN_SIGNATURES INCREMENTAL_FS
EROFS_FS EROFS_FS_XATTR EROFS_FS_POSIX_ACL EROFS_FS_SECURITY EROFS_FS_ZIP
EROFS_FS_ZIP_ZSTD ZSTD_COMPRESS ZSTD_DECOMPRESS
EROFS_FS_PCPU_KTHREAD EROFS_FS_PCPU_KTHREAD_HIPRI LIBCRC32C LZ4_DECOMPRESS
CRYPTO_LZ4 CRYPTO_ZSTD CRYPTO_CHACHA20POLY1305 RD_LZ4
HIDRAW HID_PLAYSTATION PLAYSTATION_FF HID_SONY SONY_FF TB_J706F_GPU_MEM TRACE_GPU_MEM
""".split()
CORE_SYMBOLS = """
cgroup_freeze cgroup_enter_frozen cgroup_leave_frozen cgroup_update_frozen
dma_heap_add dma_heap_init system_heap_create cma_heap_create
erofs_module_init policydb_read kgsl_trace_gpu_mem_global memory_reclaim_write
""".split()


FCM7 = """
CC_IS_CLANG AS_IS_LLVM LD_IS_LLD CFI_CLANG CFI CFI_CLANG_SHADOW LTO_CLANG
THINLTO SHADOW_CALL_STACK HAVE_MOVE_PMD HAVE_MOVE_PUD KFENCE USERFAULTFD
MEMCG_SWAP ARM64_4K_PAGES STRICT_MODULE_RWX MODULE_SIG MODULE_SIG_ALL VMAP_STACK USERFAULTFD_MOVE
MODULE_SIG_FORCE MODULE_SIG_SHA512 MODVERSIONS MODULE_UNLOAD IKCONFIG
REFCOUNT_FULL SECURITY_DMESG_RESTRICT SECURITY_PERF_EVENTS_RESTRICT
PSTORE PSTORE_RAM PSTORE_CONSOLE TB_J706F_RAMOOPS FUSE_FS FUSE_PASSTHROUGH WIREGUARD
TB_J706F_RENDER_WALT
""".split()
FCM7_SYMBOLS = """
__cfi_check __cfi_slowpath __kfence_alloc kfence_init kfence_handle_page_fault
SyS_close_range SyS_pidfd_getfd SyS_openat2 SyS_epoll_pwait2
""".split()


def verify(out, config, stage, linked, cfi_permissive=False):
    if cfi_permissive and stage != "fcm7":
        raise ValueError("Permissive CFI requires fcm7")
    values = set(config.splitlines())
    if not cfi_permissive and any(v.startswith(b"CONFIG_CFI_PERMISSIVE=") for v in values):
        raise ValueError("CONFIG_CFI_PERMISSIVE requires explicit bringup mode")
    if stage == "row":
        return
    if stage not in ("net", "core", "fcm7"):
        raise ValueError("Unknown Android compatibility stage")
    required = set(NETWORK)
    symbols = set(NET_SYMBOLS)
    if stage in ("core", "fcm7"):
        required.update(CORE)
        symbols.update(CORE_SYMBOLS)
        if b"CONFIG_PSI_DEFAULT_DISABLED=y" in values:
            raise ValueError("PSI must be available at boot")
    if stage == "fcm7":
        required.update(FCM7)
        symbols.update(FCM7_SYMBOLS)
        modular = b"CONFIG_QCA_CLD_WLAN=m" in values
        required.add("CC_OPTIMIZE_FOR_PERFORMANCE" if modular else "CC_OPTIMIZE_FOR_SIZE")
        disabled = {"ANDROID_LOW_MEMORY_KILLER", "BPF_UNPRIV_DEFAULT_OFF",
                    "CC_OPTIMIZE_FOR_SIZE" if modular else "CC_OPTIMIZE_FOR_PERFORMANCE"}
        if b"# CONFIG_BPF_UNPRIV_DEFAULT_OFF is not set" not in values:
            raise ValueError("Android netd requires CONFIG_BPF_UNPRIV_DEFAULT_OFF disabled")
        if cfi_permissive:
            required.add("CFI_PERMISSIVE")
        for key in sorted(disabled):
            if any(v.startswith(f"CONFIG_{key}=".encode()) for v in values):
                raise ValueError(f"fcm7 requires CONFIG_{key} disabled")
        for param in (b"KFENCE_SAMPLE_INTERVAL=100", b"KFENCE_NUM_OBJECTS=255"):
            if b"CONFIG_" + param not in values:
                raise ValueError("Unexpected KFENCE sampling parameters")
    for key in sorted(required):
        if f"CONFIG_{key}=y".encode() not in values:
            raise ValueError(f"{stage} requires CONFIG_{key}=y")
    if linked:
        table = (out / "System.map").read_text().splitlines()
        found = {m.group(1) for line in table if
                 (m := re.fullmatch(r"[0-9a-f]+ [Tt] (\w+)(?:\$[0-9a-f]{32})?(?:\.cfi|\.llvm\.[0-9]+)*", line))}
        if stage in ("core", "fcm7") and not any(re.fullmatch(
                r"[0-9a-f]+ [Dd] __tracepoint_gpu_mem_total", line) for line in table):
            raise ValueError("Missing linked GPU memory tracepoint")
        if stage == "fcm7":
            # SYSCALL_DEFINE3 emits sys_* aliases for the SyS_* bodies.
            # ThinLTO can retain just the alias used by the syscall table.
            for name in ("close_range", "pidfd_getfd", "openat2", "epoll_pwait2"):
                if "sys_" + name in found:
                    found.add("SyS_" + name)
            # __read_mostly data survives even if the static handlers inline.
            if not any(re.fullmatch(
                    r"[0-9a-f]+ [DdBb] sysctl_memfd_noexec(?:\$[0-9a-f]{32})?(?:\.llvm\.[0-9]+)?", line)
                    for line in table):
                raise ValueError("Missing linked sysctl_memfd_noexec data")
        if symbols - found:
            raise ValueError(f"Missing {stage} symbols: {sorted(symbols - found)}")
        print(f"Verified {stage} profile with {len(required)} options and "
              f"{len(symbols)} linked functions")
