/* SPDX-License-Identifier: GPL-2.0-only */
/* For QEMU initramfs tests of the production kernel without PL011. */
#ifndef J706F_VIRT_CONSOLE_H
#define J706F_VIRT_CONSOLE_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static inline int guest_console(void)
{
	int fd = open("/dev/guest-kmsg", O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return errno == ENOENT ? 0 : -1;
	if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
		return -1;
	if (fd > STDERR_FILENO)
		close(fd);
	return 0;
}

#ifdef J706F_LOCKDEP
static int check_lockdep(void)
{
    unsigned enabled = 0;
    unsigned long classes = 0;
    char line[256];
    FILE *f = fopen("/proc/lockdep_stats", "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, " lock-classes: %lu", &classes) == 1)
            continue;
        if (sscanf(line, " debug_locks: %u", &enabled) == 1)
            break;
    }
    fclose(f);
    printf("VIRT LOCKDEP classes=%lu debug_locks=%u\n", classes, enabled);
    return classes && enabled == 1 ? 0 : -1;
}
#endif

#endif
