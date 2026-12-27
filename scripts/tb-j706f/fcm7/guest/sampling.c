// SPDX-License-Identifier: GPL-2.0-only
/* Aggregate-only sampling check for BOOT_AUDIT=y on a disposable guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

struct kfence_stats {
    long allocations, frees;
};

static int read_kfence_stats(struct kfence_stats *st)
{
    char buf[128];
    int enabled;
    long bugs;
    int fd = open("/sys/module/kfence/parameters/stats", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    if (sscanf(buf, "enabled=%d allocations=%ld frees=%ld bugs=%ld",
               &enabled, &st->allocations, &st->frees, &bugs) != 4 ||
        enabled != 1 || bugs || st->allocations < 0 || st->frees < 0) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

int kfence_test(void)
{
    struct kfence_stats start, finish;
    if (read_kfence_stats(&start))
        return -1;
    /* Repeated ordinary file opens exercise the kernel allocation path. */
    for (unsigned i = 0; i < 150; i++) {
        int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return -1;
        char c;
        ssize_t n = read(fd, &c, 1);
        close(fd);
        if (n != 1)
            return -1;
        usleep(20000);
        if (i < 50 || i % 5)
            continue;
        if (read_kfence_stats(&finish))
            return -1;
        if (finish.allocations > start.allocations && finish.frees > start.frees) {
            printf("VIRT KFENCE allocations=%ld frees=%ld bugs=0\n",
                   finish.allocations - start.allocations, finish.frees - start.frees);
            return 0;
        }
    }
    errno = ETIMEDOUT;
    return -1;
}
