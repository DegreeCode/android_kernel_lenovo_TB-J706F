// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android API 30 / ARM64. Reads only feature summaries and this process's
 * cgroup. Never opens a pinned program, loads code, changes attachments,
 * freezes tasks or mounts filesystems. DMA probes operate on fresh buffers.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

/* Mirror the syscall UAPI for NDKs predating the kernel backports. */
struct heap_alloc {
    uint64_t len;
    uint32_t fd, fd_flags;
    uint64_t heap_flags;
};
struct cpu_sync { uint64_t flags; };
struct prog_query {
    uint32_t target_fd, attach_type, query_flags, attach_flags;
    uint64_t prog_ids;
    uint32_t prog_cnt, pad;
};
#define HEAP_ALLOC _IOWR('H', 0, struct heap_alloc)
#define BUF_SYNC _IOW('b', 0, struct cpu_sync)
#define QUERY_CMD 16
#define QUERY_EFFECTIVE 1
#define BPFFS_MAGIC 0xcafe4a11U
#define CGROUP2_MAGIC 0x63677270U
#define NELTS(a) (sizeof(a) / sizeof((a)[0]))
_Static_assert(sizeof(struct heap_alloc) == 24 && HEAP_ALLOC == 0xc0184800U,
               "Android DMA heap ioctl layout");
_Static_assert(BUF_SYNC == 0x40086200U, "Android dma-buf sync layout");
_Static_assert(offsetof(struct prog_query, prog_ids) == 16 &&
               offsetof(struct prog_query, prog_cnt) == 24 &&
               sizeof(struct prog_query) == 32, "BPF_PROG_QUERY layout");

static unsigned checks, failed, passed;
static int strict_dma;

/* Only literals or fixed static names are interpolated into JSON. */
static void emit(const char *key, const char *status, const char *step,
                 int err, int64_t value)
{
    if (!strcmp(status, "error") || !strcmp(status, "invalid") ||
        (strict_dma && !strncmp(key, "dma_", 4) && strcmp(status, "ok")))
        ++failed;
    else if (!strcmp(status, "ok"))
        ++passed;
    printf("%s\"%s\":{\"status\":\"%s\",\"step\":\"%s\",\"errno\":%d,\"value\":",
           checks++ ? "," : "", key, status, step, err);
    if (value < 0)
        printf("null}");
    else
        printf("%" PRId64 "}", value);
}

static void fault(const char *key, const char *where, int err)
{
    const char *kind = "error";
    switch (err) {
    case EACCES: case EPERM: kind = "denied"; break;
    case ENOENT: case ENOTDIR: case ENODEV: kind = "missing"; break;
    case EOPNOTSUPP: case ENOSYS: case ENOTTY: kind = "unsupported"; break;
    case ENOMEM: case EMFILE: case ENFILE: kind = "resource"; break;
    default: break;
    }
    emit(key, kind, where, err, -1);
}

/* Bounded reads. A truncated record must never support a negative claim. */
static int text_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t n = 0;
    int err = 0;
    if (fd < 0)
        return errno;
    for (;;) {
        ssize_t got = read(fd, buf + n, size - n);
        if (got == 0)
            break;
        if (got < 0) {
            if (errno == EINTR)
                continue;
            err = errno;
            break;
        }
        n += (size_t)got;
        if (n == size) {
            err = EOVERFLOW;
            break;
        }
    }
    close(fd);
    if (!err)
        buf[n] = 0;
    return err;
}

static void numeric(const char *key, const char *path, int allow_max)
{
    char buf[128], *end;
    int err = text_file(path, buf, sizeof(buf));
    if (err) {
        fault(key, "read", err);
        return;
    }
    if (allow_max && !strcmp(buf, "max\n")) {
        emit(key, "ok", "unlimited", 0, -1);
        return;
    }
    errno = 0;
    long long val = strtoll(buf, &end, 10);
    if (errno || end == buf || val < 0 || (*end && strcmp(end, "\n")))
        emit(key, "invalid", "format", 0, -1);
    else
        emit(key, "ok", "read", 0, val);
}

static int mounted(const char *key, const char *path, uint32_t magic)
{
    struct statfs fs;
    if (statfs(path, &fs)) {
        fault(key, "statfs", errno);
        return 0;
    }
    int present = (uint32_t)fs.f_type == magic;
    emit(key, present ? "ok" : "not_mounted", "statfs", 0, present);
    return present;
}

static void filesystems(void)
{
    char buf[16384];
    static const char *const names[] = {
        "cgroup2", "bpf", "erofs", "f2fs", "ext4", "incremental-fs",
        "binder", "selinuxfs"
    };
    int err = text_file("/proc/filesystems", buf, sizeof(buf));
    for (size_t i = 0; i < NELTS(names); ++i) {
        char key[48], token[48];
        snprintf(key, sizeof(key), "fs_%s", names[i]);
        if (err) {
            fault(key, "filesystems", err);
            continue;
        }
        snprintf(token, sizeof(token), "\t%s\n", names[i]);
        int present = strstr(buf, token) != NULL;
        emit(key, present ? "ok" : "unsupported", "registered", 0, present);
    }
}

static void pressure(const char *key, const char *path, int need_full)
{
    char buf[1024];
    int err = text_file(path, buf, sizeof(buf));
    if (err) {
        fault(key, "read", err);
        return;
    }
    if (!strncmp(buf, "some avg10=", 11) && strstr(buf, " avg60=") &&
        strstr(buf, " avg300=") && strstr(buf, " total=") &&
        (!need_full || strstr(buf, "\nfull avg10=")))
        emit(key, "ok", "format", 0, -1);
    else
        emit(key, "invalid", "format", 0, -1);
}

static void android_service(const char *key, const char *property)
{
#ifdef __ANDROID__
    char state[PROP_VALUE_MAX];
    if (__system_property_get(property, state) <= 0) {
        emit(key, "unknown", "property_unavailable", 0, -1);
        return;
    }
    int running = !strcmp(state, "running");
    emit(key, running ? "ok" : "not_running", "init", 0, running);
#else
    (void)property;
    emit(key, "not_applicable", "non_android", 0, -1);
#endif
}

/* Reading only our own CapEff avoids even a query attempt on stock shell.
 * Never interpret lack of CAP_NET_ADMIN as lack of kernel support.
 */
static void program_counts(int v2)
{
    static const struct { const char *key; uint32_t hook; } hooks[] = {
        {"query_ingress", 0}, {"query_egress", 1},
        {"query_sock_create", 2}, {"query_sock_ops", 3},
        {"query_bind4", 8}, {"query_bind6", 9},
        {"query_connect4", 10}, {"query_connect6", 11}
    };
    char buf[16384];
    int err = text_file("/proc/self/status", buf, sizeof(buf));
    uint64_t caps = 0;
    char *eff = err ? NULL : strstr(buf, "\nCapEff:");
    int known = eff && sscanf(eff + 8, "%" SCNx64, &caps) == 1;
    int allowed = known && !!(caps & (UINT64_C(1) << 12));
    int fd = -1;
    if (allowed && v2) {
        fd = open("/sys/fs/cgroup", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            err = errno;
    }
    for (size_t i = 0; i < NELTS(hooks); ++i) {
        const char *name = hooks[i].key;
        if (!known)
            emit(name, "skipped", "capability_unavailable", err, -1);
        else if (!allowed)
            emit(name, "skipped", "no_cap_net_admin", 0, -1);
        else if (!v2)
            emit(name, "skipped", "no_verified_mount", 0, -1);
        else if (fd < 0)
            fault(name, "open_cgroup", err);
        else {
#ifdef __NR_bpf
            struct prog_query attr = {
                .target_fd = (uint32_t)fd,
                .attach_type = hooks[i].hook,
                .query_flags = QUERY_EFFECTIVE
            };
            if (!syscall(__NR_bpf, QUERY_CMD, &attr, sizeof(attr)))
                emit(name, "ok", "effective_count", 0, attr.prog_cnt);
            else if (errno == EINVAL)
                emit(name, "unsupported", "query_or_hook", EINVAL, -1);
            else
                fault(name, "query", errno);
#else
            emit(name, "skipped", "no_syscall_header", 0, -1);
#endif
        }
    }
    if (fd >= 0)
        close(fd);
}

static void cgroup_files(int v2)
{
    static const char *const attrs[] = {
        "cgroup.freeze", "cgroup.events", "memory.high", "memory.max"
    };
    char buf[8192], path[PATH_MAX], *save = NULL, *member = NULL;
    int err = text_file("/proc/self/cgroup", buf, sizeof(buf));
    if (!err) {
        for (char *p = strtok_r(buf, "\n", &save); p; p = strtok_r(NULL, "\n", &save))
            if (!strncmp(p, "0::/", 4)) {
                member = p + 3;
                break;
            }
    }
    for (size_t i = 0; i < NELTS(attrs); ++i) {
        const char *name = attrs[i];
        if (!v2 || err || !member || strstr(member, "..")) {
            emit(name, "skipped", "no_verified_membership", err, -1);
            continue;
        }
        if (!strcmp(member, "/")) {
            emit(name, "not_applicable", "root_cgroup", 0, -1);
            continue;
        }
        int len = snprintf(path, sizeof(path), "/sys/fs/cgroup%s/%s", member, name);
        if (len < 0 || (size_t)len >= sizeof(path)) {
            fault(name, "path", ENAMETOOLONG);
            continue;
        }
        if (i != 1) {
            numeric(name, path, i >= 2);
            continue;
        }
        char events[2048];
        int e = text_file(path, events, sizeof(events));
        if (e)
            fault(name, "read", e);
        else if (strstr(events, "frozen 0\n"))
            emit(name, "ok", "frozen", 0, 0);
        else if (strstr(events, "frozen 1\n"))
            emit(name, "ok", "frozen", 0, 1);
        else
            emit(name, "unsupported", "no_frozen_field", 0, -1);
    }
}

static int sync_dma(int fd, uint64_t flags)
{
    struct cpu_sync req = { .flags = flags };
    int rc;
    do {
        rc = ioctl(fd, BUF_SYNC, &req);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static void dma_heap(const char *key, const char *node, size_t page)
{
    enum { RW = 3, END = 4 };
    struct heap_alloc req = { .len = page + 1, .fd_flags = O_CLOEXEC | O_RDWR };
    const char *step = "open";
    int fd = -1, err = 0, bad = 0, heap = open(node, O_RDONLY | O_CLOEXEC);
    void *base = MAP_FAILED, *alias = MAP_FAILED;
    if (heap < 0) {
        fault(key, step, errno);
        return;
    }
    step = "allocate";
    if (ioctl(heap, HEAP_ALLOC, &req) < 0)
        goto failed_call;
    fd = (int)req.fd;
    step = "cloexec";
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0)
        goto failed_call;
    if (!(flags & FD_CLOEXEC)) {
        bad = 1;
        goto done;
    }
    step = "size";
    off_t length = lseek(fd, 0, SEEK_END);
    if (length < 0)
        goto failed_call;
    if ((uint64_t)length != 2 * page) {
        bad = 1;
        goto done;
    }
    step = "mmap_all";
    base = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED)
        goto failed_call;
    step = "mmap_offset";
    alias = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, (off_t)page);
    if (alias == MAP_FAILED)
        goto failed_call;
    step = "sync_start";
    if (sync_dma(fd, RW) < 0)
        goto failed_call;

    volatile unsigned char *bytes = base, *tail = alias;
    step = "zero_fill";
    for (size_t i = 0; i < page * 2; ++i) {
        if (bytes[i]) {
            bad = 1;
            break;
        }
    }
    if (!bad) {
        step = "shared_offset";
        bytes[page] = 0x5a;
        bytes[2 * page - 1] = 0xa5;
        bad = tail[0] != 0x5a || tail[page - 1] != 0xa5;
        bytes[page] = bytes[2 * page - 1] = 0;
    }
    if (sync_dma(fd, RW | END) < 0) {
        step = "sync_end";
        goto failed_call;
    }
    goto done;

failed_call:
    err = errno;
done:
    if (alias != MAP_FAILED)
        munmap(alias, page);
    if (base != MAP_FAILED)
        munmap(base, 2 * page);
    if (fd >= 0)
        close(fd);
    close(heap);
    if (bad)
        emit(key, "invalid", step, err, -1);
    else if (err)
        fault(key, step, err);
    else
        emit(key, "ok", "pages", 0, 2);
}

int main(void)
{
    const char *strict = getenv("COMPAT_PROBE_STRICT");
    long page = sysconf(_SC_PAGESIZE);
    strict_dma = strict && !strcmp(strict, "1");
    printf("{\"schema\":1,\"checks\":{");
    filesystems();
    int v2 = mounted("cgroup2_mount", "/sys/fs/cgroup", CGROUP2_MAGIC);
    mounted("bpffs_mount", "/sys/fs/bpf", BPFFS_MAGIC);
    cgroup_files(v2);
    program_counts(v2);
    numeric("policyvers", "/sys/fs/selinux/policyvers", 0);
    numeric("enforcing", "/sys/fs/selinux/enforce", 0);
    numeric("bpf_jit", "/proc/sys/net/core/bpf_jit_enable", 0);
    numeric("unprivileged_bpf_disabled", "/proc/sys/kernel/unprivileged_bpf_disabled", 0);
    pressure("psi_cpu", "/proc/pressure/cpu", 0);
    pressure("psi_io", "/proc/pressure/io", 1);
    pressure("psi_memory", "/proc/pressure/memory", 1);
    android_service("netd", "init.svc.netd");
    android_service("lmkd", "init.svc.lmkd");
    struct stat ion;
    if (stat("/dev/ion", &ion))
        fault("ion_device", "stat", errno);
    else
        emit("ion_device", S_ISCHR(ion.st_mode) ? "ok" : "invalid", "character_device", 0, -1);
    if (page > 0 && page <= 65536) {
        emit("page_bytes", "ok", "sysconf", 0, page);
        dma_heap("dma_system", "/dev/dma_heap/system", (size_t)page);
        dma_heap("dma_cma", "/dev/dma_heap/linux,cma", (size_t)page);
    } else {
        emit("page_bytes", "invalid", "sysconf", 0, -1);
        emit("dma_system", "skipped", "page_size", 0, -1);
        emit("dma_cma", "skipped", "page_size", 0, -1);
    }
    printf("},\"summary\":{\"ok\":%u,\"failed\":%u,\"other\":%u}}\n",
           passed, failed, checks - passed - failed);
    return failed ? 1 : 0;
}
