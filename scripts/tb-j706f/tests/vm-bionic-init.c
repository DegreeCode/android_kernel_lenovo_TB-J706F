// SPDX-License-Identifier: GPL-2.0-only
/* Only start the two isolated Android-runtime probes on QEMU virt. */
#include <asm/errno.h>
#include <linux/signal.h>
#include "vm-common.h"

static void run(const char *const *argv, const char *const *env)
{
	long child, pid, status = -1;
	int code = -1;

	child = call(clone, SIGCHLD, 0, 0, 0, 0);
	if (child < 0)
		check("fork", child);
	if (!child) {
		call(execve, argv[0], argv, env, 0, 0);
		call(exit_group, 127, 0, 0, 0, 0);
		__builtin_unreachable();
	}

	pid = call(wait4, child, &code, 0, 0, 0);
	if (pid == child && code == 0)
		status = 0;
	else if (code > 0)
		status = -code;
	check(argv[0], status);
}

void _start(void)
{
	static const char * const arm64[] = { "/system/bin/probe64", NULL };
	static const char * const arm32[] = { "/system/bin/probe32", NULL };
	static const char * const env[] = {
		"ANDROID_DATA=/tmp", "ANDROID_ROOT=/system",
		"ANDROID_RUNTIME_ROOT=/apex/com.android.runtime", NULL,
	};
	static const char virt[] = "linux,dummy-virt";
	char name[32];
	long fd;

	mount_fs("proc", "/proc");
	mount_fs("sysfs", "/sys");
	fd = open_file("/proc/device-tree/compatible", O_RDONLY);
	if (call(read, fd, name, sizeof(name), 0, 0) != sizeof(virt))
		check("virt only", -ENODEV);
	for (int i = 0; i < sizeof(virt); i++)
		if (name[i] != virt[i])
			check("virt only", -ENODEV);
	call(close, fd, 0, 0, 0, 0);
	mount_fs("devtmpfs", "/dev");
	mount_fs("binder", "/binder");
	mount_fs("tmpfs", "/tmp");
	run(arm64, env);
	run(arm32, env);
	write_str("J706F BIONIC PASS\n");
	finish();
}
