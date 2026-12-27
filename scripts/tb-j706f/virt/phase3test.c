// SPDX-License-Identifier: GPL-2.0-only
/* Run in a disposable child of the ARM64 virt guest's init. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/memfd.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* Android API 30 headers predate these interfaces. */
#ifndef F_SEAL_EXEC
#define F_SEAL_EXEC 0x0020
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#define MADV_PAGEOUT 21
#endif
#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_close_range
#define __NR_close_range 436
#endif
#ifndef __NR_pidfd_getfd
#define __NR_pidfd_getfd 438
#endif

_Static_assert(DMA_BUF_IOCTL_EXPORT_SYNC_FILE == 0xc0086202U &&
	       DMA_BUF_IOCTL_IMPORT_SYNC_FILE == 0x40086203U, "sync file ABI");
_Static_assert(__NR_close_range == 436 && __NR_pidfd_getfd == 438, "fd ABI");

#define REQUIRE(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "phase3 line %d: %s (errno %d)\n",	\
			__LINE__, #cond, errno);			\
		_exit(1);						\
	}								\
} while (0)

static void test_memfd(size_t size)
{
	struct stat st;
	int fd, seals;
	void *map;

	fd = syscall(__NR_memfd_create, "default", 0);
	REQUIRE(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0111));
	REQUIRE(!close(fd));
	REQUIRE(syscall(__NR_memfd_create, "both", MFD_NOEXEC_SEAL | MFD_EXEC)
		== -1 && errno == EINVAL);
	fd = syscall(__NR_memfd_create, "sealed", MFD_NOEXEC_SEAL);
	REQUIRE(fd >= 0 && !ftruncate(fd, size));
	REQUIRE(!fstat(fd, &st) && !(st.st_mode & 0111));
	seals = fcntl(fd, F_GET_SEALS);
	REQUIRE(seals == F_SEAL_EXEC);
	REQUIRE(fchmod(fd, 0700) == -1 && errno == EPERM);
	map = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	REQUIRE(map == MAP_FAILED && errno == EPERM);
	map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	REQUIRE(map != MAP_FAILED);
	REQUIRE(mprotect(map, size, PROT_READ | PROT_EXEC) == -1 &&
		errno == EACCES);
	REQUIRE(!munmap(map, size) && !close(fd));

	fd = syscall(__NR_memfd_create, "exec", MFD_EXEC | MFD_ALLOW_SEALING);
	REQUIRE(fd >= 0 && !ftruncate(fd, size));
	REQUIRE(!fstat(fd, &st) && (st.st_mode & 0111));
	REQUIRE(!fcntl(fd, F_ADD_SEALS, F_SEAL_EXEC));
	seals = fcntl(fd, F_GET_SEALS);
	REQUIRE(seals >= 0 && (seals & F_SEAL_EXEC));
	REQUIRE(fchmod(fd, st.st_mode & ~0111) == -1 && errno == EPERM);
	map = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	REQUIRE(map != MAP_FAILED);
	REQUIRE(!mprotect(map, size, PROT_READ));
	REQUIRE(!mprotect(map, size, PROT_READ | PROT_EXEC));
	REQUIRE(!munmap(map, size) && !close(fd));
}

static void test_madvise(size_t size)
{
	unsigned char *map;

	map = mmap(NULL, size, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(map != MAP_FAILED);
	memset(map, 0x5a, size);
	REQUIRE(!madvise(map, size, MADV_COLD));
	REQUIRE(!madvise(map, size, MADV_PAGEOUT));
	for (size_t i = 0; i < size; i++)
		REQUIRE(map[i] == 0x5a);
	REQUIRE(!munmap(map, size));
}

static void test_sync_file(size_t size)
{
	struct dma_heap_allocation_data alloc = {
		.len = size, .fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct dma_buf_export_sync_file out = { 0 };
	struct dma_buf_import_sync_file in = { .flags = DMA_BUF_SYNC_READ };
	struct pollfd pfd = { .events = POLLIN };
	int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);

	REQUIRE(heap >= 0 && !ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc));
	REQUIRE(!close(heap));
	REQUIRE(ioctl(alloc.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &out) == -1 &&
		errno == EINVAL);
	out.flags = DMA_BUF_SYNC_READ;
	REQUIRE(!ioctl(alloc.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &out));
	REQUIRE(fcntl(out.fd, F_GETFD) == FD_CLOEXEC);
	pfd.fd = out.fd;
	REQUIRE(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
	in.fd = out.fd;
	REQUIRE(!ioctl(alloc.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in));
	REQUIRE(!close(out.fd));
	out.flags = DMA_BUF_SYNC_RW;
	REQUIRE(!ioctl(alloc.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &out));
	in.fd = out.fd;
	in.flags = DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_END;
	REQUIRE(ioctl(alloc.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in) == -1 &&
		errno == EINVAL);
	in.flags = DMA_BUF_SYNC_WRITE;
	REQUIRE(!ioctl(alloc.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in));
	REQUIRE(!close(out.fd) && !close(alloc.fd));
}

static int test_unshare(void *arg)
{
	int fd = *(int *)arg;

	REQUIRE(!syscall(__NR_close_range, fd, UINT_MAX, CLOSE_RANGE_UNSHARE));
	REQUIRE(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
	return 0;
}

static void test_fds(void)
{
	static _Alignas(16) unsigned char stack[65536];
	int pipefd[2], fd, pidfd, copy, status;
	pid_t child;

	REQUIRE(!pipe2(pipefd, O_NONBLOCK));
	fd = fcntl(pipefd[1], F_DUPFD, 64);
	REQUIRE(fd >= 64);
	REQUIRE(syscall(__NR_close_range, fd, fd - 1, 0) == -1 &&
		errno == EINVAL);
	REQUIRE(syscall(__NR_close_range, fd, fd, 1) == -1 && errno == EINVAL);
	REQUIRE(!syscall(__NR_close_range, fd, UINT_MAX, CLOSE_RANGE_CLOEXEC));
	REQUIRE(fcntl(fd, F_GETFD) == FD_CLOEXEC);
	REQUIRE(fcntl(pipefd[1], F_GETFD) == 0);
	child = clone(test_unshare, stack + sizeof(stack),
		      CLONE_FILES | SIGCHLD, &fd);
	REQUIRE(child > 0 && waitpid(child, &status, 0) == child);
	REQUIRE(WIFEXITED(status) && !WEXITSTATUS(status));
	REQUIRE(fcntl(fd, F_GETFD) == FD_CLOEXEC);
	REQUIRE(!syscall(__NR_close_range, fd, fd, 0));
	REQUIRE(fcntl(fd, F_GETFD) == -1 && errno == EBADF);

	/* Only the target has a write end when we ask for the duplicate. */
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
		char ch;

		REQUIRE(poll(&pfd, 1, 5000) == 1);
		REQUIRE(read(pipefd[0], &ch, 1) == 1 && ch == 'x');
		_exit(0);
	}
	pidfd = syscall(__NR_pidfd_open, child, 0);
	REQUIRE(pidfd >= 0 && !close(pipefd[1]));
	REQUIRE(syscall(__NR_pidfd_getfd, pidfd, pipefd[1], 1) == -1 &&
		errno == EINVAL);
	copy = syscall(__NR_pidfd_getfd, pidfd, pipefd[1], 0);
	REQUIRE(copy >= 0 && fcntl(copy, F_GETFD) == FD_CLOEXEC);
	REQUIRE(write(copy, "x", 1) == 1);
	REQUIRE(waitpid(child, &status, 0) == child);
	REQUIRE(WIFEXITED(status) && !WEXITSTATUS(status));
}

int phase3test(void)
{
	pid_t child = fork();
	int status;

	if (!child) {
		long size = sysconf(_SC_PAGESIZE);

		REQUIRE(size > 0);
		test_memfd(size);
		test_madvise(64 * size);
		test_sync_file(size);
		test_fds();
		_exit(0);
	}
	return child < 0 || waitpid(child, &status, 0) != child ||
		!WIFEXITED(status) || WEXITSTATUS(status);
}
