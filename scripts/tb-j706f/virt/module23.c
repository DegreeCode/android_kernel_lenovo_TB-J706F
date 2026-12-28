// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 QEMU virt PID 1. Never deploy this ramdisk on hardware. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#ifndef EXPECT_RELEASE
#error EXPECT_RELEASE must be defined by the guest harness
#endif
#ifndef EXPECT_MODULES
#error EXPECT_MODULES must be defined by the guest harness
#endif

#define COMPAT "/sys/firmware/devicetree/base/compatible"
#define ORDER_CAP (EXPECT_MODULES * 256 + 512)

static int kmsg = -1;
static char order_buf[ORDER_CAP];
static char *paths[EXPECT_MODULES];

#define klog(...) dprintf(kmsg, __VA_ARGS__)

static void poweroff(void)
{
    sync();
    syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_POWER_OFF, NULL);
    klog("<3>VIRT FAIL modules reboot errno=%d\n", errno);
    for (;;)
        pause();
}

static void setup_fail(const char *stage, int err)
{
    klog("<3>VIRT FAIL setup=%s errno=%d\n", stage, err);
    poweroff();
}

static int read_file(const char *path, char *buf, size_t cap, size_t *out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t len = 0;

    if (fd < 0)
        return -1;
    while (len < cap) {
        ssize_t n = read(fd, buf + len, cap - len);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            {
                int saved = errno;

                close(fd);
                errno = saved;
                return -1;
            }
        }
        if (!n)
            break;
        len += (size_t)n;
    }
    if (len == cap) {
        close(fd);
        errno = EOVERFLOW;
        return -1;
    }
    if (close(fd) < 0)
        return -1;
    *out = len;
    return 0;
}

static int parse_order(size_t len)
{
    size_t pos = 0;
    int count = 0;

    while (pos < len) {
        size_t start = pos;
        const char *newline = memchr(order_buf + pos, '\n', len - pos);
        size_t end = newline ? (size_t)(newline - order_buf) : len;
        size_t n = end - start;
        size_t j;

        if (!n || n >= 256)
            return -1;
        if (n < 3 || memcmp(order_buf + start + n - 3, ".ko", 3))
            return -1;
        for (j = 0; j < n; j++) {
            unsigned char c = (unsigned char)order_buf[start + j];

            if (c <= 0x20 || c >= 0x7f)
                return -1;
        }
        if (count >= EXPECT_MODULES)
            return -1;
        order_buf[end] = '\0';
        paths[count++] = order_buf + start;
        pos = newline ? end + 1 : len;
    }
    return count == EXPECT_MODULES ? 0 : -1;
}

static int check_live(const char *module)
{
    const char *base = strrchr(module, '/');
    char path[320], state[24];
    size_t len;

    base = base ? base + 1 : module;
    snprintf(path, sizeof(path), "/sys/module/%.*s/initstate",
             (int)strlen(base) - 3, base);
    for (char *p = path; *p; ++p)
        if (*p == '-')
            *p = '_';
    if (read_file(path, state, sizeof(state) - 1, &len))
        return errno;
    state[len] = 0;
    return strcmp(state, "live\n") ? EIO : 0;
}

int main(void)
{
    struct utsname uts;
    char compat[64];
    size_t len = 0;
    int loaded = 0;
    int i;

    if (getpid() != 1)
        return 2;
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kmsg < 0) {
        syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_POWER_OFF, NULL);
        for (;;)
            pause();
    }

    if (uname(&uts))
        setup_fail("uname", errno);
    if (strcmp(uts.machine, "aarch64"))
        setup_fail("machine", ENOEXEC);
    if (strcmp(uts.release, EXPECT_RELEASE))
        setup_fail("release", ENOEXEC);
    if (mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV, NULL) &&
        errno != EBUSY)
        setup_fail("sysfs", errno);
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV, NULL) &&
        errno != EBUSY)
        setup_fail("proc", errno);

    if (read_file(COMPAT, compat, sizeof(compat) - 1, &len) || !len)
        setup_fail("dt_compatible", errno ? errno : ENOENT);
    compat[len] = '\0';
    if (strcmp(compat, "linux,dummy-virt"))
        setup_fail("qemu_virt_only", ENODEV);

    if (read_file("/order", order_buf, sizeof(order_buf) - 1, &len))
        setup_fail("order_read", errno);
    order_buf[len] = '\0';
    if (parse_order(len))
        setup_fail("order_parse", EINVAL);

    /* An unsigned Kbuild object must be rejected before its init routine. */
    int control = open("/unsigned.ko", O_RDONLY | O_CLOEXEC);
    if (control < 0)
        setup_fail("negative_control", errno);
    if (syscall(__NR_finit_module, control, "", 0) != -1 || errno != ENOKEY)
        setup_fail("signature_enforcement", errno);
    close(control);
    klog("<5>VIRT UNSIGNED rejected=ENOKEY\n");

    klog("<4>VIRT START modules release=%s count=%d\n",
         EXPECT_RELEASE, EXPECT_MODULES);

    for (i = 0; i < EXPECT_MODULES; i++) {
        char path[32];
        int fd, err;
        long rc;

        snprintf(path, sizeof(path), "/m/%02d.ko", i);
        klog("<5>VIRT BEGIN %s\n", paths[i]);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            setup_fail("open", errno);
        rc = syscall(__NR_finit_module, fd, "", 0);
        err = rc == 0 ? check_live(paths[i]) : errno;
        close(fd);
        klog("<5>VIRT MODULE %s errno=%d\n", paths[i], err);
        if (!err)
            loaded++;
    }
    klog("<5>VIRT DONE modules=%d loaded=%d\n", EXPECT_MODULES, loaded);
    usleep(100000);
    poweroff();
}
