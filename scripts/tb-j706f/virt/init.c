// SPDX-License-Identifier: GPL-2.0-only
/* Disposable QEMU ARM64 virt initramfs only. No physical block devices. */
#define _GNU_SOURCE
#include "console.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <linux/reboot.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup"
#define PARENT CG "/test-tree"
#define LEAF PARENT "/leaf"
#define PEER CG "/test-peer"
#define FREEZE "/cgroup.freeze"
#define PROCS "/cgroup.procs"

static unsigned failures, skips;

static void report(const char *name, const char *status, int error)
{
    printf("VIRT %s %s errno=%d\n", status, name, error);
    failures += !strcmp(status, "FAIL");
    skips += !strcmp(status, "SKIP");
}

static int directory(const char *path)
{
    return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    int err = errno;
    close(fd);
    if (n < 0) {
        errno = err;
        return -1;
    }
    buf[n] = 0;
    return 0;
}

static int put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, value, strlen(value));
    int err = errno;
    close(fd);
    if (n != (ssize_t)strlen(value)) {
        errno = n < 0 ? err : EIO;
        return -1;
    }
    return 0;
}

static int wait_child(pid_t child, int *status, int polls)
{
    for (int i = 0; i < polls; ++i) {
        pid_t got = waitpid(child, status, WNOHANG);
        if (got == child)
            return 0;
        if (got < 0 && errno != EINTR)
            return -1;
        usleep(10000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static void run_probe(int grouped)
{
    pid_t pid = fork();
    if (!pid) {
        if (grouped && put(PEER PROCS, "0\n") < 0)
            _exit(125);
        if (setenv("COMPAT_PROBE_STRICT", "1", 1))
            _exit(126);
        execl("/probe", "probe", (char *)NULL);
        _exit(126);
    }
    if (pid < 0) {
        report("probe_fork", "FAIL", errno);
        return;
    }
    int st = 0;
    if (wait_child(pid, &st, 1500)) {
        int error = errno;
        kill(pid, SIGKILL);
        wait_child(pid, &st, 100);
        report("probe_wait", "FAIL", error);
        return;
    }
    printf("VIRT PROBE exit=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    /* DMA heaps are required here. Other skips are in the probe JSON. */
    report("probe_process", WIFEXITED(st) && !WEXITSTATUS(st) ? "PASS" : "FAIL", 0);
}

static int wait_state(const char *group, int populated, int frozen)
{
    char file[128], buf[1024];
    snprintf(file, sizeof(file), "%s/cgroup.events", group);
    for (int i = 0; i < 500; ++i) {
        if (read_text(file, buf, sizeof(buf)))
            return -1;
        int p = -1, f = -1;
        char *save = NULL;
        for (char *s = strtok_r(buf, "\n", &save); s; s = strtok_r(NULL, "\n", &save)) {
            if (sscanf(s, "populated %d", &p) != 1)
                (void)sscanf(s, "frozen %d", &f);
        }
        if (p == populated && f == frozen)
            return 0;
        if (f < 0 || p < 0) {
            errno = EPROTO;
            return -1;
        }
        usleep(10000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static int heartbeat(atomic_uint *pulse, int running)
{
    unsigned prior = atomic_load(pulse);
    for (int i = 0; i < (running ? 300 : 20); ++i) {
        usleep(10000);
        if (atomic_load(pulse) != prior) {
            if (running)
                return 0;
            errno = EBUSY;
            return -1;
        }
    }
    if (running) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}

static void freeze_test(void)
{
    int st = 0, error = 0;
    const char *step = "freezer_setup";
    char id[32], req[32];
    pid_t pid = -1;
    int have_parent = 0, have_leaf = 0;
    atomic_uint *pulse = mmap(NULL, sizeof(*pulse), PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (pulse == MAP_FAILED)
        goto bad;
    atomic_init(pulse, 0);
    if (mkdir(PARENT, 0755))
        goto bad;
    have_parent = 1;
    if (mkdir(LEAF, 0755))
        goto bad;
    have_leaf = 1;
    if (access(LEAF FREEZE, F_OK)) {
        report("freezer_unavailable", "SKIP", errno);
        goto cleanup;
    }
    pid = fork();
    if (pid < 0)
        goto bad;
    if (pid == 0) {
        for (;;) {
            atomic_fetch_add(pulse, 1);
            usleep(5000);
        }
    }
    snprintf(id, sizeof(id), "%d\n", (int)pid);
    step = "freezer_membership";
    if (put(LEAF PROCS, id) || wait_state(LEAF, 1, 0) || heartbeat(pulse, 1))
        goto bad;
    step = "freezer_parent";
    if (put(PARENT FREEZE, "1\n") || wait_state(PARENT, 1, 1) ||
        wait_state(LEAF, 1, 1) || heartbeat(pulse, 0) ||
        read_text(LEAF FREEZE, req, sizeof(req)))
        goto bad;
    if (strcmp(req, "0\n")) {
        errno = EPROTO;
        goto bad;
    }
    report(step, "PASS", 0);
    step = "freezer_nested";
    if (put(LEAF FREEZE, "1\n") || put(PARENT FREEZE, "0\n") ||
        wait_state(PARENT, 1, 0) || wait_state(LEAF, 1, 1) || heartbeat(pulse, 0))
        goto bad;
    report(step, "PASS", 0);
    step = "freezer_migration";
    if (put(PEER PROCS, id) || wait_state(LEAF, 0, 1) ||
        wait_state(PEER, 1, 0) || heartbeat(pulse, 1) ||
        put(LEAF PROCS, id) || wait_state(LEAF, 1, 1) || heartbeat(pulse, 0))
        goto bad;
    report(step, "PASS", 0);
    step = "freezer_thaw";
    if (put(LEAF FREEZE, "0\n") || wait_state(LEAF, 1, 0) || heartbeat(pulse, 1))
        goto bad;
    report(step, "PASS", 0);
    goto cleanup;
bad:
    error = errno;
    report(step, "FAIL", error);
cleanup:
    if (have_parent)
        put(PARENT FREEZE, "0\n");
    if (have_leaf)
        put(LEAF FREEZE, "0\n");
    if (pid > 0) {
        kill(pid, SIGKILL);
        if (wait_child(pid, &st, 300) || wait_state(LEAF, 0, 0))
            report("freezer_reap", "FAIL", errno);
    }
    if (pulse != MAP_FAILED)
        munmap(pulse, sizeof(*pulse));
    if (have_leaf && rmdir(LEAF))
        report("freezer_leaf_cleanup", "FAIL", errno);
    if (have_parent && rmdir(PARENT))
        report("freezer_parent_cleanup", "FAIL", errno);
}

/* Compare every byte, including the tail, in non-page-aligned intervals. */
static int compare_files(void)
{
    int src = open("/expected", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (src < 0)
        return -1;
    int dst = open("/mnt/payload", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int err = 0;
    struct stat a, b;
    unsigned char x[4093], y[4093];
    if (dst < 0 || fstat(src, &a) || fstat(dst, &b)) {
        err = errno;
        goto out;
    }
    if (!S_ISREG(a.st_mode) || !S_ISREG(b.st_mode) ||
        a.st_size < 1 || a.st_size > 32*1024*1024 || a.st_size != b.st_size) {
        err = EINVAL;
        goto out;
    }
    for (off_t off = 0; off < a.st_size; ) {
        size_t n = (size_t)(a.st_size - off);
        if (n > sizeof(x))
            n = sizeof(x);
        if (pread(src, x, n, off) != (ssize_t)n ||
            pread(dst, y, n, off) != (ssize_t)n || memcmp(x, y, n)) {
            err = EIO;
            goto out;
        }
        off += (off_t)n;
    }
    if (pread(dst, y, 1, b.st_size) != 0)
        err = EIO;
    if (!err)
        printf("VIRT EROFS compared=%lld\n", (long long)b.st_size);
out:
    if (dst >= 0)
        close(dst);
    close(src);
    errno = err;
    return err ? -1 : 0;
}

static void erofs_test(void)
{
    const char *step = "erofs_fixture";
    int img = open("/erofs.img", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int loop = -1, attached = 0, mounted = 0;
    struct loop_info64 info = {0};
    struct statfs fs;
    if (img < 0)
        goto bad;
    step = "erofs_loop";
    loop = open("/dev/loop0", O_RDONLY | O_CLOEXEC);
    if (loop < 0 || ioctl(loop, LOOP_SET_FD, img))
        goto bad;
    attached = 1;
    if (ioctl(loop, LOOP_GET_STATUS64, &info))
        goto bad;
    if (!(info.lo_flags & LO_FLAGS_READ_ONLY)) {
        errno = EROFS;
        goto bad;
    }
    step = "erofs_mount";
    if (!directory("/mnt") || mount("/dev/loop0", "/mnt", "erofs",
                                   MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
        goto bad;
    mounted = 1;
    if (statfs("/mnt", &fs))
        goto bad;
    if ((uint32_t)fs.f_type != UINT32_C(0xe0f5e1e2) || !(fs.f_flags & MS_RDONLY)) {
        errno = EINVAL;
        goto bad;
    }
    step = "erofs_payload";
    if (compare_files())
        goto bad;
    report(step, "PASS", 0);
    goto cleanup;
bad:
    report(step, "FAIL", errno);
cleanup:
    if (mounted && umount("/mnt"))
        report("erofs_unmount", "FAIL", errno);
    if (attached && ioctl(loop, LOOP_CLR_FD, 0))
        report("erofs_detach", "FAIL", errno);
    if (loop >= 0)
        close(loop);
    if (img >= 0)
        close(img);
}

static void make_device(const char *file, const char *node, mode_t kind)
{
    char buf[64];
    unsigned major_id, minor_id;
    if (!read_text(file, buf, sizeof(buf)) &&
        sscanf(buf, "%u:%u", &major_id, &minor_id) == 2 &&
        mknod(node, kind | 0600, makedev(major_id, minor_id)) && errno != EEXIST)
        report("device_setup", "FAIL", errno);
}

static void devices(void)
{
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755") == 0)
        return;
    if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755")) {
        report("devices", "FAIL", errno);
        return;
    }
    directory("/dev/dma_heap");
    make_device("/sys/class/block/loop0/dev", "/dev/loop0", S_IFBLK);
    make_device("/sys/class/dma_heap/system/dev", "/dev/dma_heap/system", S_IFCHR);
    make_device("/sys/class/dma_heap/reserved/dev", "/dev/dma_heap/reserved", S_IFCHR);
    make_device("/sys/class/dma_heap/linux,cma/dev", "/dev/dma_heap/linux,cma", S_IFCHR);
    make_device("/sys/class/misc/ion/dev", "/dev/ion", S_IFCHR);
}

extern int netcheck(void);
#ifdef J706F_ANDROID17_OBJECTS
extern int socktest(void);
extern int objecttest(void);
extern int btftest(void);
extern int ringtest(void);
#endif
extern int maptest(void);
extern int phase3test(void);
#ifdef J706F_FCM7
extern int movetest(void);
extern int kfence_test(void);
extern int mmtest(void);
extern int psi_reopen(void);
extern int uffdtest(void);
extern int unix_dgram_test(void);
extern int phase22test(bool after_policy);
extern int binderstress(void);
extern int mmstress(void);
extern int wgtunnel(void);


#endif

static void reclaim_test(void)
{
    const char *path = PEER "/memory.reclaim";
    int rc = put(path, "0 swappiness=0\n");
    if (rc < 0) {
        report("memory_reclaim", errno == ENOENT ? "SKIP" : "FAIL", errno);
        return;
    }
    int ok = put(path, "0 swappiness=200\n") == 0 &&
             put(path, "0 swappiness=201\n") < 0 && errno == EINVAL &&
             put(path, "4096\n") < 0 && errno == EAGAIN;
    report("memory_reclaim", ok ? "PASS" : "FAIL", ok ? 0 : errno);
}

int main(void)
{
    if (getpid() != 1)
        return 2;
    if (guest_console())
        return 3;
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("VIRT START");
    char dt[256];
    if (!directory("/sys") || mount("sysfs", "/sys", "sysfs", 0, NULL) ||
        read_text("/sys/firmware/devicetree/base/compatible", dt, sizeof(dt)) ||
        strcmp(dt, "linux,dummy-virt")) {
        report("require_qemu_virt", "FAIL", errno);
        for (;;)
            pause();
    }
    if (!directory("/proc") || mount("proc", "/proc", "proc", 0, NULL)) {
        report("proc", "FAIL", errno);
        goto done;
    }
#ifdef J706F_LOCKDEP
    report("lockdep_start", check_lockdep() == 0 ? "PASS" : "FAIL", 0);
#endif
    directory("/dev");
    devices();
    report("phase3", phase3test() == 0 ? "PASS" : "FAIL", 0);
    if (!directory("/tmp") || mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, NULL))
        report("tmpfs", "FAIL", errno);
    if (mount("bpf", "/sys/fs/bpf", "bpf", 0, NULL))
        report("bpffs", "SKIP", errno);
    if (mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL))
        report("selinuxfs", "SKIP", errno);
    if (mount("none", CG, "cgroup2", 0, NULL)) {
        report("cgroup2_mount", "FAIL", errno);
        run_probe(0);
    } else {
        if (put(CG "/cgroup.subtree_control", "+memory\n") < 0)
            report("memcg_controller", "SKIP", errno);
        if (mkdir(PEER, 0755)) {
            report("probe_cgroup", "FAIL", errno);
            run_probe(0);
        } else {
            reclaim_test();
#ifdef J706F_FCM7
#ifdef J706F_LOCKDEP
            report("psi_reopen", psi_reopen() == 0 ? "PASS" : "FAIL", 0);
#endif
            report("memory_pressure", mmtest() == 0 ? "PASS" : "FAIL", 0);
#ifdef J706F_HEADLESS
            report("move_data", movetest() == 0 ? "PASS" : "FAIL", 0);
            puts("VIRT AUDIT_ONLY move_counters kfence_counters");
#else
            report("move_tables", movetest() == 0 ? "PASS" : "FAIL", 0);
            report("kfence", kfence_test() == 0 ? "PASS" : "FAIL", 0);
#endif
#endif
            run_probe(1);
#ifdef J706F_ANDROID17_OBJECTS
            /* Program and map charges persist until deferred RCU cleanup.
             * Use one bounded allowance for this disposable guest suite. */
            const struct rlimit limit = {128U << 20, 128U << 20};
            if (setrlimit(RLIMIT_MEMLOCK, &limit))
                report("bpf_memlock", "FAIL", errno);
#endif
            int map = maptest();
            report("array_mmap", map == 0 ? "PASS" : map == 4 ? "SKIP" : "FAIL", 0);
            report("sock_addr", netcheck() == 0 ? "PASS" : "FAIL", 0);
#ifdef J706F_ANDROID17_OBJECTS
            report("ringtest", ringtest() == 0 ? "PASS" : "FAIL", 0);
            report("btftest", btftest() == 0 ? "PASS" : "FAIL", 0);
            report("objecttest", objecttest() == 0 ? "PASS" : "FAIL", 0);
            report("socktest", socktest() == 0 ? "PASS" : "FAIL", 0);
#endif
            freeze_test();
            if (rmdir(PEER))
                report("peer_cleanup", "FAIL", errno);
        }
        if (umount(CG))
            report("cgroup2_unmount", "FAIL", errno);
    }
    erofs_test();
#ifdef J706F_FCM7
    report("phase22", phase22test(false) == 0 ? "PASS" : "FAIL", 0);
    report("wgtunnel", wgtunnel() == 0 ? "PASS" : "FAIL", 0);
    report("binderstress", binderstress() == 0 ? "PASS" : "FAIL", 0);
    /* The private policy is deliberately last and only exists in this VM. */
    int policy_ready = uffdtest() == 0;
    report("uffd", policy_ready ? "PASS" : "FAIL", 0);
    if (policy_ready) {
        report("phase22_uffd", phase22test(true) == 0 ? "PASS" : "FAIL", 0);
        report("mmstress", mmstress() == 0 ? "PASS" : "FAIL", 0);
#ifdef J706F_LOCKDEP
        report("lockdep_end", check_lockdep() == 0 ? "PASS" : "FAIL", 0);
#endif
        int error = unix_dgram_test();
        report("unix_dgram", error ? "FAIL" : "PASS", error);
    }
#endif
done:
    printf("VIRT DONE failures=%u skips=%u\n", failures, skips);
    sync();
    syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_POWER_OFF, NULL);
    report("poweroff", "FAIL", errno);
    for (;;)
        pause();
}
