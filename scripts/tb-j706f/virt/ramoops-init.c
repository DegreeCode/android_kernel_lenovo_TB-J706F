// SPDX-License-Identifier: GPL-2.0-only
/* This program is PID 1 only inside a disposable QEMU virt machine.
 * Never expose saved log text to the host. No block device access.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#define PARAM "/sys/module/ramoops/parameters/"
#define TREE "/sys/firmware/devicetree/base/"
#define PREVIOUS "/sys/fs/pstore/console-ramoops-0"
#define MARKER "pearl-audit release=" EXPECT_RELEASE " stage="
#define VERSION "Linux version " EXPECT_RELEASE
#define RUN "pearl-virt-roundtrip-" RUN_ID
#define CHUNK 262144U

static char previous[CHUNK + 1];

static int read_small(const char *path, char *value, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t nr = read(fd, value, n - 1);
    close(fd);
    if (nr < 1)
        return -1;
    value[nr] = 0;
    return 0;
}

static int match_size(const char *param, unsigned expected)
{
    char value[64], *end;
    if (read_small(param, value, sizeof(value)))
        return 0;
    unsigned long actual = strtoul(value, &end, 0);
    return actual == expected && (!*end || !strcmp(end, "\n"));
}

static int load_previous(void)
{
    int fd = open(PREVIOUS, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    size_t n = 0;
    while (n < CHUNK) {
        ssize_t nr = read(fd, previous + n, CHUNK - n);
        if (nr < 0 && errno == EINTR)
            continue;
        if (nr < 0) {
            close(fd);
            return -1;
        }
        if (!nr)
            break;
        n += (size_t)nr;
    }
    close(fd);
    if (!n || n == CHUNK || memchr(previous, '\0', n))
        return -1;
    previous[n] = 0;
    return 1;
}

static int write_roundtrip_marker(void)
{
    static const char value[] = "<3>" RUN "\n";
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t nr = write(fd, value, sizeof(value) - 1);
    close(fd);
    return nr == (ssize_t)(sizeof(value) - 1) ? 0 : -1;
}

static const char *stage(const char *key)
{
    const char *s = strstr(previous, key);
    if (!s || !strchr(" \r\n\t", s[strlen(key)]) || strstr(s + 1, key))
        return NULL;
    return s;
}

/*
 * Production has no serial console. Check the current boot before allowing
 * either a seed reboot or a successful poweroff, even for rejected pools.
 */
static int production_boot(void)
{
    unsigned long long next = 0;
    int banner = 0, ok = 0;
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0)
        return 0;
    for (;;) {
        char record[8193]; /* CONSOLE_EXT_LOG_MAX plus a terminator */
        unsigned long long seq, usec;
        unsigned int priority;
        char flags, separator;
        const char *line;
        ssize_t n = read(fd, record, sizeof(record) - 1);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN) {
            ok = banner;
            break;
        }
        /* EPIPE means the reader fell behind. A nonzero first sequence
         * also means records were already overwritten before open.
         */
        if (n <= 0 || record[n - 1] != '\n' || memchr(record, '\0', n))
            break;
        record[n] = 0;
        if (sscanf(record, "%u,%llu,%llu,%c%c", &priority, &seq, &usec,
                   &flags, &separator) != 5 || separator != ';' || seq != next)
            break;
        next++;
        line = memchr(record, ';', n);
        if (!line)
            break;
        line++;
        if (!strncmp(line, "Linux version ", sizeof("Linux version ") - 1)) {
            if (banner || strncmp(line, VERSION " ", sizeof(VERSION)))
                break;
            banner = 1;
        }
        if (strstr(line, "pearl-audit release=") || strstr(line, "BUG:") ||
            strstr(line, "Oops:") || strstr(line, "refcount_t:") ||
            strstr(line, "CFI failure") || strstr(line, "Internal error:") ||
            strstr(line, "Kernel panic"))
            break;
        if (strstr(line, "WARNING: CPU:") &&
            !(strstr(line, "drivers/soc/qcom/socinfo.c:") &&
              strstr(line, " socinfo_init+")))
            break;
    }
    close(fd);
    return ok;
}

static void stop(unsigned command)
{
    fflush(stdout);
    syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, command, NULL);
    puts("VIRT FAIL ramoops_reboot");
    for (;;)
        pause();
}

int main(void)
{
    struct utsname u;
    char value[96];
    if (getpid() != 1 || uname(&u) || strcmp(u.machine, "aarch64") ||
        strcmp(u.release, EXPECT_RELEASE) ||
        mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV, NULL) ||
        read_small(TREE "compatible", value, sizeof(value)) ||
        strcmp(value, "linux,dummy-virt") ||
        read_small(TREE "chosen/pearl-test-id", value, sizeof(value)) ||
        strcmp(value, RUN_ID))
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("VIRT START ramoops");
    const char *step = "layout";
    if (!EXPECT_AUDIT && !production_boot())
        goto fail;
    if (!match_size(PARAM "mem_address", EXPECT_ADDRESS))
        goto fail;
    if (!EXPECT_ADDRESS) {
        if (!match_size(PARAM "mem_size", 0))
            goto fail;
        puts("VIRT PASS ramoops unclaimed=1");
        stop(LINUX_REBOOT_CMD_POWER_OFF);
    }
    if (!match_size(PARAM "mem_size", 4 * CHUNK) ||
        !match_size(PARAM "record_size", CHUNK) ||
        !match_size(PARAM "console_size", CHUNK) ||
        !match_size(PARAM "ftrace_size", CHUNK) ||
        !match_size(PARAM "pmsg_size", CHUNK))
        goto fail;
    step = "mount";
    if (mount("pstore", "/sys/fs/pstore", "pstore",
              MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
        goto fail;
    step = "read";
    int old = load_previous();
    if (old < 0)
        goto fail;
    if (!old) {
        step = "seed";
        if (write_roundtrip_marker())
            goto fail;
        puts("VIRT RAMOOPS fresh=1 seeded=1");
        sync();
        stop(LINUX_REBOOT_CMD_RESTART);
    }
    step = "prior_run";
    const char *run = stage(RUN);
    if (!run)
        goto fail;
    if (EXPECT_AUDIT) {
        const char *early, *late;

        step = "early";
        early = stage(MARKER "early");
        if (!early)
            goto fail;
        step = "late";
        late = stage(MARKER "late");
        if (!late)
            goto fail;
        step = "order";
        if (!(early < late && late < run))
            goto fail;
    } else {
        const char *version = stage(VERSION);

        step = "version";
        if (!version || version >= run ||
            strstr(previous, "pearl-audit release="))
            goto fail;
    }
    step = "healthy";
    if (strstr(previous, "Kernel panic") || strstr(previous, "CFI failure") ||
        strstr(previous, "fault=panic") || strstr(previous, "stack-protector:") ||
        strstr(previous, "Internal error:") || strstr(previous, MARKER "panic"))
        goto fail;
    if (EXPECT_AUDIT)
        puts("VIRT PASS ramoops prior=1 early=1 late=1 order=1");
    stop(LINUX_REBOOT_CMD_POWER_OFF);
fail:
    /* Headless failures must never emit the guest shutdown event. */
    if (!EXPECT_AUDIT)
        for (;;)
            pause();
    printf("VIRT FAIL ramoops step=%s errno=%d\n", step, errno);
    stop(LINUX_REBOOT_CMD_POWER_OFF);
}
