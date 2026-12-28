// SPDX-License-Identifier: GPL-2.0-only
/* QEMU-only memory pressure fixture.  No pressure on the root group. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SCENARIO "/sys/fs/cgroup/pearl-memory"
#define LMK_MINFREE "/sys/module/lowmemorykiller/parameters/minfree"
#define SYS_PSI "/proc/pressure/memory"

static int read_file(const char *path, char *data, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, data, size - 1);
    close(fd);
    if (n <= 0)
        return -1;
    data[n] = 0;
    return 0;
}

static int set_file(const char *path, const char *buf)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, buf, strlen(buf));
    close(fd);
    return n != (ssize_t)strlen(buf);
}

static int pressure_total(const char *path, unsigned long long *total,
                          unsigned long long *full)
{
    char buf[256];
    if (read_file(path, buf, sizeof(buf)) || strncmp(buf, "some ", 5))
        return -1;
    char *line = strstr(buf, "\nfull ");
    char *s = strstr(buf, " total=");
    if (!line || !s || s >= line || sscanf(s, " total=%llu", total) != 1)
        return -1;
    s = strstr(line, " total=");
    return !s || (full && sscanf(s, " total=%llu", full) != 1);
}

static int monitor(int ep, const char *path, const char *trigger,
                   unsigned key)
{
    struct epoll_event ev = { .events = EPOLLPRI, .data.u32 = key };
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (write(fd, trigger, strlen(trigger)) != (ssize_t)strlen(trigger) ||
        epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int charge_child(void)
{
    char current[64];
    unsigned long long bytes;
    const size_t size = 8U * 1024 * 1024;
    if (set_file(SCENARIO "/cgroup.procs", "0\n"))
        return 1;
    volatile unsigned char *data = mmap(NULL, size, PROT_READ | PROT_WRITE,
                                        MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (data == MAP_FAILED)
        return 2;
    /* 4.14 samples a runnable reclaiming task as FULL on scheduler ticks.
     * Keep the child active across several polling windows by recycling
     * the upper 6 MiB. Only this guest's 8 MiB anonymous area is touched.
     */
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start))
        return 6;
    size_t first = 0;
    for (;;) {
        for (size_t off = first; off < size; off += 4096)
            data[off] = 0x65;
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            return 6;
        if (now.tv_sec > start.tv_sec + 2 ||
            (now.tv_sec == start.tv_sec + 2 && now.tv_nsec >= start.tv_nsec))
            break;
        first = 2U * 1024 * 1024;
        if (madvise((void *)(data + first), size - first, MADV_DONTNEED))
            return 7;
    }
    if (read_file(SCENARIO "/memory.current", current, sizeof(current)) ||
        sscanf(current, "%llu", &bytes) != 1 || bytes < size)
        return 3;
    for (size_t off = 0; off < size; off += 4096)
        if (data[off] != 0x65)
            return 4;
    return munmap((void *)data, size) == 0 ? 0 : 5;
}

#ifdef J706F_LOCKDEP
/* Each descriptor owns a trigger. Exercise concurrent last-close and
 * recreation as well as clean teardown when the timer has just expired.
 * The subsequent memory test checks actual notifications independently.
 */
static int churn(void)
{
    for (int i = 0; i < 32; i++) {
        int ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0)
            return 1;
        int fd = monitor(ep, "/proc/pressure/cpu", "some 1 500000\n", 1);
        if (fd < 0) {
            close(ep);
            return 1;
        }
        if (i % 2)
            usleep(5000);
        close(ep);
        close(fd);
    }
    return 0;
}

int psi_reopen(void)
{
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (!pid) {
        alarm(30);
        _exit(churn());
    }
    int result = churn(), status = 0;
    pid_t got;
    do {
        got = waitpid(pid, &status, 0);
    } while (got < 0 && errno == EINTR);
    if (result || got != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        return 1;
    puts("VIRT PSI reopen=64 workers=2");
    return 0;
}
#endif

int mmtest(void)
{
    char buf[256];
    if (getpid() != 1 || sysconf(_SC_PAGESIZE) != 4096 ||
        read_file("/sys/firmware/devicetree/base/compatible", buf, sizeof(buf)) ||
        strcmp(buf, "linux,dummy-virt"))
        return 1;
    if (!access(LMK_MINFREE, F_OK) || errno != ENOENT ||
        mkdir(SCENARIO, 0755))
        return 1;
    unsigned long long before, after, local = 0, full = 0, high, max, oom, killed;
    int result = 1, ep = -1, global = -1, group = -1, some = -1;
    int st = 0, reaped = 0;
    unsigned seen = 0;
    const char *step = "limits";
    pid_t pid = -1;
    if (set_file(SCENARIO "/memory.max", "67108864\n") ||
        set_file(SCENARIO "/memory.high", "2097152\n") ||
        pressure_total(SYS_PSI, &before, NULL))
        goto done;
    step = "system_some";
    ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0)
        goto done;
    global = monitor(ep, SYS_PSI, "some 1 500000\n", 1);
    if (global < 0)
        goto done;
    step = "group_full";
    group = monitor(ep, SCENARIO "/memory.pressure", "full 1 500000\n", 2);
    if (group < 0)
        goto done;
    /* Wake the group's poll worker at the onset of direct reclaim even
     * while the child is still runnable. Require both events separately. */
    step = "group_some";
    some = monitor(ep, SCENARIO "/memory.pressure", "some 1 500000\n", 4);
    if (some < 0)
        goto done;
    step = "child";
    pid = fork();
    if (pid < 0)
        goto done;
    if (!pid) {
        close(some);
        close(group);
        close(global);
        close(ep);
        alarm(12);
        _exit(charge_child());
    }
    step = "events";
    for (unsigned i = 0; i < 300 && (!reaped || seen != 7); i++) {
        struct epoll_event events[3];
        int count = epoll_wait(ep, events, 3, 50);
        if (count < 0 && errno != EINTR)
            goto done;
        for (int j = 0; j < count; ++j) {
            if (events[j].events != EPOLLPRI)
                goto done;
            seen |= events[j].data.u32;
        }
        if (!reaped) {
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r < 0 && errno != EINTR)
                goto done;
            reaped = r == pid;
            if (reaped && (!WIFEXITED(st) || WEXITSTATUS(st)))
                goto done;
        }
    }
    if (pressure_total(SCENARIO "/memory.pressure", &local, &full))
        goto done;
    if (!reaped || seen != 7) {
        errno = ETIMEDOUT;
        goto done;
    }
    step = "accounting";
    if (pressure_total(SYS_PSI, &after, NULL) || after <= before || !local || !full ||
        read_file(SCENARIO "/memory.events", buf, sizeof(buf)) ||
        sscanf(buf, "low %*u high %llu max %llu oom %llu oom_kill %llu",
               &high, &max, &oom, &killed) != 4 || !high || max || oom || killed)
        goto done;
    printf("VIRT MEMORY system_some=1 group_full=1 high=%llu oom=0 charged_mib=8 "
           "group_some=1 some_us=%llu full_us=%llu\n", high, local, full);
    result = 0;
done:
    if (result)
        printf("VIRT FAIL memory step=%s errno=%d seen=%u child=%d "
               "some_us=%llu full_us=%llu\n", step, errno, seen, st, local, full);
    if (pid > 0 && !reaped) {
        kill(pid, SIGKILL);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
    }
    if (ep >= 0)
        close(ep);
    if (some >= 0)
        close(some);
    if (group >= 0)
        close(group);
    if (global >= 0)
        close(global);
    if (rmdir(SCENARIO))
        result = 1;
    return result;
}
