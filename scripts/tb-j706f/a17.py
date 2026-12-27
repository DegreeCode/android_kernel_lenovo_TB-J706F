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
FS_VERITY FS_VERITY_BUILTIN_SIGNATURES INCREMENTAL_FS
EROFS_FS EROFS_FS_XATTR EROFS_FS_POSIX_ACL EROFS_FS_SECURITY EROFS_FS_ZIP
EROFS_FS_PCPU_KTHREAD EROFS_FS_PCPU_KTHREAD_HIPRI LIBCRC32C LZ4_DECOMPRESS
CRYPTO_LZ4 CRYPTO_ZSTD CRYPTO_CHACHA20POLY1305 RD_LZ4
HIDRAW HID_PLAYSTATION PLAYSTATION_FF HID_SONY SONY_FF TB_J706F_GPU_MEM TRACE_GPU_MEM
""".split()
CORE_SYMBOLS = """
cgroup_freeze cgroup_enter_frozen cgroup_leave_frozen cgroup_update_frozen
dma_heap_add dma_heap_init system_heap_create cma_heap_create
erofs_module_init policydb_read kgsl_trace_gpu_mem_global memory_reclaim_write
""".split()


def verify(out, config, stage, linked):
    if stage == "row":
        return
    if stage not in ("net", "core"):
        raise ValueError("Unknown Android compatibility stage")
    required = set(NETWORK)
    symbols = set(NET_SYMBOLS)
    values = set(config.splitlines())
    if stage == "core":
        required.update(CORE)
        symbols.update(CORE_SYMBOLS)
        if b"CONFIG_PSI_DEFAULT_DISABLED=y" in values:
            raise ValueError("PSI must be available at boot")
    for key in sorted(required):
        if f"CONFIG_{key}=y".encode() not in values:
            raise ValueError(f"{stage} requires CONFIG_{key}=y")
    if linked:
        table = (out / "System.map").read_text().splitlines()
        found = {m.group(1) for line in table if
                 (m := re.fullmatch(r"[0-9a-f]+ [Tt] (\w+)", line))}
        if stage == "core" and not any(re.fullmatch(
                r"[0-9a-f]+ [Dd] __tracepoint_gpu_mem_total", line) for line in table):
            raise ValueError("Missing linked GPU memory tracepoint")
        if symbols - found:
            raise ValueError(f"Missing {stage} symbols: {sorted(symbols - found)}")
        print(f"Verified {stage} profile with {len(required)} options and "
              f"{len(symbols)} linked functions")
