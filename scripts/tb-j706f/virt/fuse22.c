// SPDX-License-Identifier: GPL-2.0-only
/* A one-file server. Any read or write sent through the daemon fails. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../include/uapi/linux/fuse.h"

#ifndef RWF_NOWAIT
#define RWF_NOWAIT 8
#endif

static int serve(int control, int lower)
{
	static uint8_t request[131072] __attribute__((aligned(8)));
	struct fuse_in_header *in = (void *)request;
	int opens = 0;

	for (;;) {
		struct {
			struct fuse_out_header hdr;
			union {
				struct fuse_init_out init;
				struct fuse_entry_out entry;
				struct fuse_attr_out info;
				struct fuse_open_out open;
			};
		} reply = {0};
		ssize_t n = read(control, request, sizeof(request));
		struct fuse_attr attr = {
			.ino = 2, .mode = S_IFREG | 0600, .nlink = 1,
			.size = 4096, .blksize = 4096,
		};

		if (n < 0 && errno == ENODEV)
			return opens == 1 ? 0 : 1;
		if (n < (ssize_t)sizeof(*in))
			return 2;
		reply.hdr.unique = in->unique;
		reply.hdr.len = sizeof(reply.hdr);
		switch (in->opcode) {
		case FUSE_INIT:
			if (!(((struct fuse_init_in *)(in + 1))->flags &
			      FUSE_PASSTHROUGH))
				return 3;
			reply.init.major = FUSE_KERNEL_VERSION;
			reply.init.minor = FUSE_KERNEL_MINOR_VERSION;
			reply.init.flags = FUSE_PASSTHROUGH;
			reply.init.max_write = 65536;
			reply.hdr.len += sizeof(reply.init);
			break;
		case FUSE_LOOKUP:
			reply.entry.nodeid = 2;
			reply.entry.attr = attr;
			reply.entry.attr_valid = reply.entry.entry_valid = 30;
			reply.hdr.len += sizeof(reply.entry);
			break;
		case FUSE_GETATTR:
			if (in->nodeid == FUSE_ROOT_ID) {
				attr.ino = FUSE_ROOT_ID;
				attr.mode = S_IFDIR | 0700;
			}
			reply.info.attr = attr;
			reply.info.attr_valid = 30;
			reply.hdr.len += sizeof(reply.info);
			break;
		case FUSE_OPEN: {
			int id = ioctl(control, FUSE_DEV_IOC_PASSTHROUGH_OPEN, &lower);

			if (id <= 0)
				return 4;
			reply.open.fh = ++opens;
			reply.open.passthrough_fh = id;
			reply.hdr.len += sizeof(reply.open);
			break;
		}
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
			continue;
		case FUSE_FLUSH:
		case FUSE_RELEASE:
			break;
		case FUSE_READ:
		case FUSE_WRITE:
			return 5;
		default:
			reply.hdr.error = -ENOSYS;
		}
		if (write(control, &reply, reply.hdr.len) != reply.hdr.len)
			return 6;
	}
}

static int check_io(int lower)
{
	static char page[4096] __attribute__((aligned(4096)));
	struct iovec iov = { .iov_base = page, .iov_len = sizeof(page) };
	aio_context_t ctx = 0;
	struct io_event event;
	struct iocb write_op = {
		.aio_lio_opcode = IOCB_CMD_PWRITE, .aio_buf = (uintptr_t)page,
		.aio_nbytes = sizeof(page),
	};
	struct iocb *ops[] = { &write_op };
	struct timespec timeout = { .tv_sec = 5 };
	int fd = open("/tmp/fuse-mnt/file", O_RDWR | O_CLOEXEC);
	int error = 0;

	if (fd < 0)
		return errno;
	write_op.aio_fildes = fd;
	memset(page, 0x5a, sizeof(page));
	if (syscall(__NR_io_setup, 1, &ctx) ||
	    syscall(__NR_io_submit, ctx, 1, ops) != 1 ||
	    syscall(__NR_io_getevents, ctx, 1, 1, &event, &timeout) != 1)
		error = errno ? errno : EIO;
	else if (event.res != sizeof(page))
		error = event.res < 0 ? -event.res : EIO;
	if (ctx)
		syscall(__NR_io_destroy, ctx);
	if (!error) {
		memset(page, 0, sizeof(page));
		if (pread(lower, page, sizeof(page), 0) != sizeof(page) ||
		    page[0] != 0x5a || page[4095] != 0x5a)
			error = EIO;
	}
	if (!error) {
		memset(page, 0, sizeof(page));
		long n = syscall(__NR_preadv2, fd, &iov, 1, 0, 0, RWF_NOWAIT);

		if (n != sizeof(page) || page[0] != 0x5a || page[4095] != 0x5a)
			error = n < 0 ? errno : EIO;
	}
	close(fd);
	return error;
}

int test_fuse_passthrough(void)
{
	char options[128];
	int lower = -1, error = 0, status = 0;
	int control = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	pid_t pid;

	if (control < 0)
		return errno;
	lower = open("/mnt/backing", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (lower < 0 || ftruncate(lower, 4096) || mkdir("/tmp/fuse-mnt", 0700)) {
		error = errno;
		goto out;
	}
	snprintf(options, sizeof(options),
		 "fd=%d,rootmode=40000,user_id=0,group_id=0", control);
	if (mount("test", "/tmp/fuse-mnt", "fuse", MS_NOSUID | MS_NODEV, options)) {
		error = errno;
		goto out;
	}
	pid = fork();
	if (!pid) {
		alarm(20);
		_exit(serve(control, lower));
	}
	if (pid < 0)
		error = errno;
	close(control);
	control = -1;
	if (pid > 0)
		error = check_io(lower);
	if (umount("/tmp/fuse-mnt") && !error)
		error = errno;
	if (pid > 0 && (waitpid(pid, &status, 0) != pid ||
			!WIFEXITED(status) || WEXITSTATUS(status))) {
		printf("VIRT FUSE server status=%d\n", status);
		if (!error)
			error = EPROTO;
	}
out:
	if (lower >= 0)
		close(lower);
	if (control >= 0)
		close(control);
	return error;
}
