// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 virt PID 1. This initramfs has no physical devices. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

static int read_one(const char *path, void *output, size_t length)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, output, length);
    close(fd);
    return (int)n;
}

static int probe_scs(void)
{
    FILE *mem = fopen("/proc/meminfo", "r");
    if (!mem)
        return -1;
    char line[192];
    unsigned long scs = 0;
    while (fgets(line, sizeof(line), mem)) {
        if (sscanf(line, "ShadowCallStack: %lu kB", &scs) == 1)
            break;
    }
    fclose(mem);
    return scs > 0 ? 0 : -1;
}

int main(void)
{
    if (getpid() != 1 || mount("sysfs", "/sys", "sysfs", 0, NULL))
        return 2;
    char dt[256] = {};
    if (read_one("/sys/firmware/devicetree/base/compatible", dt, sizeof(dt)-1) < 1 ||
        strcmp(dt, "linux,dummy-virt"))
        return 3;
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *stage = "boot";
    struct utsname u;
    if (uname(&u) || strcmp(u.machine, "aarch64") || strcmp(u.release, EXPECT_RELEASE))
        goto fail;
    stage = "proc";
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV, NULL))
        goto fail;
    stage = "shadow_accounting";
    if (probe_scs())
        goto fail;
    puts("VIRT PASS protected_tasks");
    const char *header = "/sys/kernel/kheaders.tar.xz";
    stage = "pre_load";
    if (access(header, F_OK) == 0 || errno != ENOENT)
        goto fail;
    for (int round = 0; round < 2; ++round) {
        stage = "module_load";
        int fd = open("/kheaders.ko", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || syscall(__NR_finit_module, fd, "", 0))
            goto fail;
        close(fd);
        /* Read just the xz signature through the module's bin_attribute. */
        stage = "module_callback";
        uint8_t prefix[6];
        if (read_one(header, prefix, sizeof(prefix)) != (int)sizeof(prefix) ||
            memcmp(prefix, "\xfd" "7zXZ\0", sizeof(prefix)))
            goto fail;
        stage = "module_unload";
        if (syscall(__NR_delete_module, "kheaders", O_NONBLOCK))
            goto fail;
        if (access(header, F_OK) == 0 || errno != ENOENT)
            goto fail;
    }
    puts("VIRT PASS cross_module_load_callback_unload rounds=2");
    goto done;
fail:
    printf("VIRT FAIL %s errno=%d\n", stage, errno);
done:
    syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_POWER_OFF, NULL);
    return 1;
}
