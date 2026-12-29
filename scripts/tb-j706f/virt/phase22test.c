// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 guest. Run UFFD checks only after loading guest policy. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/memfd.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <linux/time_types.h>
#include <linux/userfaultfd.h>
#include <linux/wireguard.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_mremap
#define __NR_mremap 216
#endif
#ifndef __NR_userfaultfd
#define __NR_userfaultfd 282
#endif
#ifndef __NR_statx
#define __NR_statx 291
#endif
#ifndef __NR_openat2
#define __NR_openat2 437
#endif
#ifndef __NR_epoll_pwait2
#define __NR_epoll_pwait2 441
#endif
#ifndef __NR_mkdirat
#define __NR_mkdirat 34
#endif
#ifndef __NR_umount2
#define __NR_umount2 39
#endif
#ifndef __NR_mount
#define __NR_mount 40
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

#define PAGE_BYTES ((size_t)4096)
#define UFFD_CREATE_FLAGS (O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY)

/* ARM64 and the local UAPI headers are the ABI under test. */
_Static_assert(__NR_openat2 == 437 && __NR_epoll_pwait2 == 441,
	       "arm64 syscall numbers");
_Static_assert(sizeof(struct open_how) == 24 &&
	       offsetof(struct open_how, resolve) == 16, "open_how ABI");
_Static_assert(sizeof(struct __kernel_timespec) == 16, "time64 ABI");
_Static_assert(sizeof(struct statx) == 0x100 &&
	       offsetof(struct statx, stx_mnt_id) == 0x90 &&
	       STATX_MNT_ID == 0x1000U &&
	       STATX_ATTR_MOUNT_ROOT == 0x2000U, "statx ABI");
_Static_assert(MREMAP_DONTUNMAP == 4, "mremap ABI");
_Static_assert(UFFD_FEATURE_MINOR_SHMEM == (1 << 10) &&
	       UFFD_FEATURE_MOVE == (1 << 16) &&
	       _UFFDIO_MOVE == 5 && _UFFDIO_CONTINUE == 7, "uffd feature ABI");
_Static_assert(sizeof(struct uffdio_continue) == 32 &&
	       offsetof(struct uffdio_continue, mapped) == 24 &&
	       sizeof(struct uffdio_move) == 40 &&
	       offsetof(struct uffdio_move, move) == 32, "uffd ioctl ABI");
_Static_assert(BINDERFS_MAX_NAME == 255 &&
	       sizeof(struct binderfs_device) == 264 &&
	       offsetof(struct binderfs_device, major) == 256 &&
	       offsetof(struct binderfs_device, minor) == 260, "binderfs ABI");
_Static_assert(BINDER_CTL_ADD == _IOWR('b', 1, struct binderfs_device) &&
	       sizeof(struct binder_extended_error) == 12, "binder ABI");
_Static_assert(WG_GENL_VERSION == 1 &&
	       sizeof(WG_GENL_NAME) == sizeof("wireguard"), "wireguard ABI");

#define REQUIRE(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "phase22 line %d: %s (errno %d)\n",	\
			__LINE__, #cond, errno);			\
		_exit(1);						\
	}								\
} while (0)

static void write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	size_t len = strlen(text);

	REQUIRE(fd >= 0);
	REQUIRE(write(fd, text, len) == (ssize_t)len);
	REQUIRE(!close(fd));
}

static void check_text_fd(int fd, const char *expected)
{
	char buf[64];
	size_t len = strlen(expected);
	ssize_t n = read(fd, buf, sizeof(buf));

	REQUIRE(n == (ssize_t)len);
	REQUIRE(!memcmp(buf, expected, len));
}

static void openat2_read_ok(int dfd, const char *path,
			    unsigned long long resolve, const char *expected)
{
	struct open_how how = {
		.flags = O_RDONLY | O_CLOEXEC,
		.resolve = resolve,
	};
	long rc = syscall(__NR_openat2, dfd, path, &how, sizeof(how));
	int fd;

	REQUIRE(rc >= 0);
	fd = (int)rc;
	check_text_fd(fd, expected);
	REQUIRE(!close(fd));
}

static void openat2_err(int dfd, const char *path,
			const struct open_how *how, size_t size, int error)
{
	errno = 0;
	long rc = syscall(__NR_openat2, dfd, path, how, size);

	REQUIRE(rc == -1 && errno == error);
}

static void test_openat2(void)
{
	const char *dir = "/phase22-openat2";
	const char *out = "/phase22-outside";
	char path[128], magic[64];
	struct open_how how;
	int dirfd, rootfd, target;
	long rc;

	REQUIRE(syscall(__NR_mkdirat, (long)AT_FDCWD, dir, 0700L) == 0);
	snprintf(path, sizeof(path), "%s/inside", dir);
	write_text(path, "inside");
	snprintf(path, sizeof(path), "%s/outside", dir);
	write_text(path, "decoy");
	write_text(out, "outside");
	snprintf(path, sizeof(path), "%s/link_in", dir);
	REQUIRE(!symlink("inside", path));
	snprintf(path, sizeof(path), "%s/link_out", dir);
	REQUIRE(!symlink("../outside", path));
	snprintf(path, sizeof(path), "%s/link_root", dir);
	REQUIRE(!symlink("/inside", path));
	dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	REQUIRE(dirfd >= 0);

	/* Relative, scoped success and escape rejection. */
	openat2_read_ok(dirfd, "inside", RESOLVE_BENEATH, "inside");
	how = (struct open_how){ .flags = O_RDONLY | O_CLOEXEC,
				 .resolve = RESOLVE_BENEATH };
	openat2_err(dirfd, "../outside", &how, sizeof(how), EXDEV);
	openat2_err(dirfd, "/phase22-openat2/inside", &how, sizeof(how), EXDEV);
	openat2_err(dirfd, "link_out", &how, sizeof(how), EXDEV);
	openat2_err(dirfd, "link_root", &how, sizeof(how), EXDEV);

	/* RESOLVE_IN_ROOT treats dirfd as /, including absolute links. */
	openat2_read_ok(dirfd, "/inside", RESOLVE_IN_ROOT, "inside");
	openat2_read_ok(dirfd, "../outside", RESOLVE_IN_ROOT, "decoy");
	openat2_read_ok(dirfd, "link_out", RESOLVE_IN_ROOT, "decoy");
	openat2_read_ok(dirfd, "link_root", RESOLVE_IN_ROOT, "inside");

	how = (struct open_how){ .flags = O_RDONLY | O_CLOEXEC,
				 .resolve = RESOLVE_NO_SYMLINKS };
	openat2_err(dirfd, "link_in", &how, sizeof(how), ELOOP);

	/* Proc magic links follow normally and fail only when denied. */
	snprintf(path, sizeof(path), "%s/inside", dir);
	target = open(path, O_RDONLY | O_CLOEXEC);
	REQUIRE(target >= 0);
	snprintf(magic, sizeof(magic), "/proc/self/fd/%d", target);
	how = (struct open_how){ .flags = O_RDONLY | O_CLOEXEC,
				 .resolve = RESOLVE_NO_MAGICLINKS };
	openat2_err(AT_FDCWD, magic, &how, sizeof(how), ELOOP);
	how.resolve = 0;
	rc = syscall(__NR_openat2, AT_FDCWD, magic, &how, sizeof(how));
	REQUIRE(rc >= 0);
	check_text_fd((int)rc, "inside");
	REQUIRE(!close((int)rc));
	REQUIRE(!close(target));

	/* /proc is a separate mount, so crossing it is rejected. */
	rootfd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	REQUIRE(rootfd >= 0);
	how = (struct open_how){ .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
				 .resolve = RESOLVE_NO_XDEV };
	openat2_err(rootfd, "proc", &how, sizeof(how), EXDEV);
	how.flags = O_RDONLY | O_CLOEXEC;
	rc = syscall(__NR_openat2, dirfd, "inside", &how, sizeof(how));
	REQUIRE(rc >= 0);
	check_text_fd((int)rc, "inside");
	REQUIRE(!close((int)rc));
	REQUIRE(!close(rootfd));

	/* ABI validation and larger zero-filled open_how versions. */
	how = (struct open_how){ .flags = O_RDONLY | O_CLOEXEC,
				 .resolve = RESOLVE_BENEATH | RESOLVE_IN_ROOT };
	openat2_err(dirfd, "inside", &how, sizeof(how), EINVAL);
	how.resolve = 0x40;
	openat2_err(dirfd, "inside", &how, sizeof(how), EINVAL);
	how.resolve = 0;
	how.mode = 0600;
	openat2_err(dirfd, "inside", &how, sizeof(how), EINVAL);
	how = (struct open_how){ .flags = O_RDONLY | O_CLOEXEC };
	openat2_err(dirfd, "inside", &how, sizeof(how) - 8, EINVAL);
	how = (struct open_how){ .flags = O_RDONLY | O_CREAT | O_CLOEXEC,
				 .mode = 0600, .resolve = RESOLVE_CACHED };
	openat2_err(dirfd, "cached_new", &how, sizeof(how), EAGAIN);

	struct {
		struct open_how how;
		uint64_t extra;
	} ext = { .how = { .flags = O_RDONLY | O_CLOEXEC }, .extra = 0 };
	rc = syscall(__NR_openat2, dirfd, "inside", &ext, sizeof(ext));
	REQUIRE(rc >= 0);
	check_text_fd((int)rc, "inside");
	REQUIRE(!close((int)rc));
	ext.extra = 1;
	openat2_err(dirfd, "inside", &ext.how, sizeof(ext), E2BIG);

	/* Not reached on failure; the child exits and leaves RAM to QEMU. */
	snprintf(path, sizeof(path), "%s/link_in", dir);
	REQUIRE(!unlink(path));
	snprintf(path, sizeof(path), "%s/link_out", dir);
	REQUIRE(!unlink(path));
	snprintf(path, sizeof(path), "%s/link_root", dir);
	REQUIRE(!unlink(path));
	snprintf(path, sizeof(path), "%s/inside", dir);
	REQUIRE(!unlink(path));
	snprintf(path, sizeof(path), "%s/outside", dir);
	REQUIRE(!unlink(path));
	REQUIRE(!close(dirfd));
	REQUIRE(!rmdir(dir));
	REQUIRE(!unlink(out));
}

static void test_epoll_pwait2(void)
{
	int ep = epoll_create1(EPOLL_CLOEXEC);
	int pipefd[2];
	struct epoll_event event = { .events = EPOLLIN, .data.u32 = 42 };
	struct epoll_event out[2];
	struct __kernel_timespec ts;
	struct timespec start, end;
	long rc;
	char byte = 'x';

	REQUIRE(ep >= 0);
	REQUIRE(!pipe2(pipefd, O_CLOEXEC | O_NONBLOCK));
	REQUIRE(!epoll_ctl(ep, EPOLL_CTL_ADD, pipefd[0], &event));

	ts.tv_sec = 0;
	ts.tv_nsec = 0;
	rc = syscall(__NR_epoll_pwait2, ep, out, 2, &ts, NULL, 0);
	REQUIRE(rc == 0);

	ts.tv_nsec = 1000000000LL;
	rc = syscall(__NR_epoll_pwait2, ep, out, 2, &ts, NULL, 0);
	REQUIRE(rc == -1 && errno == EINVAL);
	ts.tv_sec = -1;
	ts.tv_nsec = 0;
	rc = syscall(__NR_epoll_pwait2, ep, out, 2, &ts, NULL, 0);
	REQUIRE(rc == -1 && errno == EINVAL);

	/* Nanosecond timeout actually waits, rather than using int ms. */
	ts.tv_sec = 0;
	ts.tv_nsec = 60000000LL;
	REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &start));
	rc = syscall(__NR_epoll_pwait2, ep, out, 2, &ts, NULL, 0);
	REQUIRE(rc == 0);
	REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &end));
	long elapsed_ms = (end.tv_sec - start.tv_sec) * 1000L +
			  (end.tv_nsec - start.tv_nsec) / 1000000L;
	REQUIRE(elapsed_ms >= 25);

	/* >32-bit seconds are accepted, and ready events return immediately. */
	REQUIRE(write(pipefd[1], &byte, 1) == 1);
	ts.tv_sec = 5000000000LL;
	ts.tv_nsec = 0;
	rc = syscall(__NR_epoll_pwait2, ep, out, 2, &ts, NULL, 0);
	REQUIRE(rc == 1);
	REQUIRE((out[0].events & EPOLLIN) && out[0].data.u32 == 42);

	REQUIRE(!close(pipefd[0]) && !close(pipefd[1]) && !close(ep));
}

static unsigned long long mount_id(const char *path)
{
	FILE *file = fopen("/proc/self/mountinfo", "re");
	char line[1024], where[512];
	unsigned long long id = 0;
	bool found = false;

	REQUIRE(file != NULL);
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%llu %*u %*s %*s %511s", &id, where) == 2 &&
		    !strcmp(where, path)) {
			found = true;
			break;
		}
	}
	REQUIRE(!ferror(file));
	REQUIRE(!fclose(file));
	REQUIRE(found);
	return id;
}

static void check_statx_path(int dfd, const char *path,
			     unsigned long long expect_mnt, bool expect_root)
{
	struct statx stx;
	long rc;

	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, dfd, path, 0,
		     STATX_BASIC_STATS | STATX_MNT_ID, &stx);
	REQUIRE(rc == 0);
	REQUIRE(stx.stx_mask & STATX_MNT_ID);
	REQUIRE(stx.stx_mnt_id == expect_mnt);
	REQUIRE(stx.stx_mnt_id != 0);
	REQUIRE(stx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT);
	REQUIRE(!!(stx.stx_attributes & STATX_ATTR_MOUNT_ROOT) == expect_root);
}

static void test_statx(void)
{
	struct statx stx;
	unsigned long long root_id = mount_id("/");
	unsigned long long proc_id = mount_id("/proc");
	int dirfd;
	long rc;

	REQUIRE(root_id != proc_id);
	check_statx_path(AT_FDCWD, "/", root_id, true);
	check_statx_path(AT_FDCWD, "/proc", proc_id, true);
	check_statx_path(AT_FDCWD, "/proc/version", proc_id, false);

	dirfd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	REQUIRE(dirfd >= 0);
	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, dirfd, "", AT_EMPTY_PATH,
		     STATX_BASIC_STATS | STATX_MNT_ID, &stx);
	REQUIRE(rc == 0);
	REQUIRE(stx.stx_mask & STATX_MNT_ID);
	REQUIRE(stx.stx_mnt_id == proc_id);
	REQUIRE(stx.stx_attributes & STATX_ATTR_MOUNT_ROOT);
	REQUIRE(!close(dirfd));
}

static void *do_mremap(void *addr, size_t old_len, size_t new_len,
		       unsigned long flags, void *new_addr)
{
	errno = 0;
	return (void *)syscall(__NR_mremap, (unsigned long)addr,
			       (unsigned long)old_len, (unsigned long)new_len,
			       flags, (unsigned long)new_addr);
}

static void test_mremap_dontunmap(void)
{
	size_t len = 2 * PAGE_BYTES;
	unsigned char *src, *dst, *shared, *moved, *fixed_src, *target, *got;
	void *bad;

	/* Private anonymous: source survives with fresh zero pages. */
	src = mmap(NULL, len, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(src != MAP_FAILED);
	memset(src, 0x5a, len);
	dst = do_mremap(src, len, len, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
	REQUIRE(dst != MAP_FAILED && dst != src);
	REQUIRE(dst[0] == 0x5a && dst[len - 1] == 0x5a);
	REQUIRE(src[0] == 0 && src[len - 1] == 0);
	src[0] = 0x33;
	REQUIRE(dst[0] == 0x5a);
	dst[len - 1] = 0x77;
	REQUIRE(src[len - 1] == 0);
	REQUIRE(!munmap(src, len) && !munmap(dst, len));

	/* ART r1 probes DONTUNMAP with MAP_SHARED | MAP_ANONYMOUS. */
	shared = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	REQUIRE(shared != MAP_FAILED);
	shared[0] = 0x6d;
	moved = do_mremap(shared, PAGE_BYTES, PAGE_BYTES,
			  MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
	REQUIRE(moved != MAP_FAILED && moved != shared);
	REQUIRE(moved[0] == 0x6d && shared[0] == 0x6d);
	moved[0] = 0x2e;
	REQUIRE(shared[0] == 0x2e);
	REQUIRE(!munmap(shared, PAGE_BYTES) && !munmap(moved, PAGE_BYTES));

	/* Fixed destination, as used by ART r1 compaction. */
	fixed_src = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	target = mmap(NULL, PAGE_BYTES, PROT_NONE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(fixed_src != MAP_FAILED && target != MAP_FAILED);
	fixed_src[0] = 0x7b;
	got = do_mremap(fixed_src, PAGE_BYTES, PAGE_BYTES,
			MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
			target);
	REQUIRE(got == target);
	REQUIRE(got[0] == 0x7b && fixed_src[0] == 0);
	REQUIRE(!munmap(fixed_src, PAGE_BYTES) && !munmap(target, PAGE_BYTES));

	/* Flag validation: DONTUNMAP needs MAYMOVE and equal lengths. */
	src = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(src != MAP_FAILED);
	src[0] = 1;
	bad = do_mremap(src, PAGE_BYTES, PAGE_BYTES, MREMAP_DONTUNMAP, NULL);
	REQUIRE(bad == MAP_FAILED && errno == EINVAL);
	bad = do_mremap(src, PAGE_BYTES, 2 * PAGE_BYTES,
			MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
	REQUIRE(bad == MAP_FAILED && errno == EINVAL);
	REQUIRE(src[0] == 1);
	REQUIRE(!munmap(src, PAGE_BYTES));
}

static int open_uffd(void)
{
	int fd = syscall(__NR_userfaultfd, UFFD_CREATE_FLAGS);

	REQUIRE(fd >= 0);
	return fd;
}

struct page_reader {
	unsigned char *addr;
	const unsigned char *expected;
	int notify;
	int mismatch;
};

static void *read_fault_page(void *arg)
{
	struct page_reader *reader = arg;
	volatile unsigned char *page = reader->addr;

	for (size_t i = 0; i < PAGE_BYTES; ++i) {
		if (page[i] != reader->expected[i]) {
			reader->mismatch = 1;
			break;
		}
	}
	if (reader->notify >= 0)
		REQUIRE(write(reader->notify, "x", 1) == 1);
	return NULL;
}

static uint64_t uffd_available;

static void test_uffd_minor(void)
{
	static const uint64_t needed =
		UFFD_FEATURE_MISSING_SHMEM | UFFD_FEATURE_MINOR_SHMEM;
	unsigned char expected[PAGE_BYTES];
	unsigned char *map;
	struct uffdio_api api = {
		.api = UFFD_API,
		.features = needed,
	};
	struct uffdio_register reg;
	struct uffdio_continue cont;
	struct uffd_msg msg;
	struct page_reader reader;
	struct pollfd pfd;
	pthread_t worker;
	size_t len = PAGE_BYTES;
	long page = sysconf(_SC_PAGESIZE);
	int uffd;
	ssize_t n;

	REQUIRE(page == (long)PAGE_BYTES);
	for (size_t i = 0; i < len; ++i)
		expected[i] = (unsigned char)(i * 7 + 3);

	/* A shared anonymous mapping is backed by shmem. Drop only its PTE. */
	map = mmap(NULL, len, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	REQUIRE(map != MAP_FAILED);
	memcpy(map, expected, len);
	REQUIRE(!madvise(map, len, MADV_DONTNEED));

	uffd = open_uffd();
	REQUIRE(!ioctl(uffd, UFFDIO_API, &api));
	uffd_available = api.features;
	REQUIRE((api.features & needed) == needed);

	reg = (struct uffdio_register){
		.range = { .start = (uint64_t)(uintptr_t)map, .len = len },
		.mode = UFFDIO_REGISTER_MODE_MINOR | UFFDIO_REGISTER_MODE_MISSING,
	};
	REQUIRE(!ioctl(uffd, UFFDIO_REGISTER, &reg));
	REQUIRE(reg.ioctls & (1ULL << _UFFDIO_CONTINUE));
	reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	REQUIRE(!ioctl(uffd, UFFDIO_REGISTER, &reg));
	REQUIRE(!(reg.ioctls & (1ULL << _UFFDIO_CONTINUE)));
	REQUIRE(!memcmp(map, expected, len));
	REQUIRE(!madvise(map, len, MADV_DONTNEED));
	reg.mode = UFFDIO_REGISTER_MODE_MINOR;
	REQUIRE(!ioctl(uffd, UFFDIO_REGISTER, &reg));
	REQUIRE(reg.ioctls & (1ULL << _UFFDIO_CONTINUE));

	reader = (struct page_reader){
		.addr = map, .expected = expected, .notify = -1,
	};
	REQUIRE(!pthread_create(&worker, NULL, read_fault_page, &reader));
	pfd = (struct pollfd){ .fd = uffd, .events = POLLIN };
	REQUIRE(poll(&pfd, 1, 5000) == 1);
	REQUIRE(pfd.revents & POLLIN);
	n = read(uffd, &msg, sizeof(msg));
	REQUIRE(n == (ssize_t)sizeof(msg));
	REQUIRE(msg.event == UFFD_EVENT_PAGEFAULT);
	REQUIRE(msg.arg.pagefault.address == (uint64_t)(uintptr_t)map);
	REQUIRE(msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_MINOR);
	REQUIRE(!(msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE));

	cont = (struct uffdio_continue){
		.range = { .start = (uint64_t)(uintptr_t)map, .len = len },
		.mode = 0,
	};
	REQUIRE(!ioctl(uffd, UFFDIO_CONTINUE, &cont));
	REQUIRE(cont.mapped == (ssize_t)len);
	REQUIRE(!pthread_join(worker, NULL));
	REQUIRE(!reader.mismatch);
	REQUIRE(!memcmp(map, expected, len));

	REQUIRE(!ioctl(uffd, UFFDIO_UNREGISTER, &reg.range));
	REQUIRE(!munmap(map, len) && !close(uffd));
}

static void test_uffd_move(void)
{
	unsigned char *dst, *src;
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MOVE };
	struct uffdio_register reg;
	struct uffdio_move move;
	struct uffdio_range wake;
	struct uffd_msg msg;
	struct page_reader reader;
	unsigned char expected[PAGE_BYTES];
	struct pollfd pfd;
	pthread_t worker;
	int done[2];
	int uffd = open_uffd();

	REQUIRE(!ioctl(uffd, UFFDIO_API, &api));
	REQUIRE(api.features & UFFD_FEATURE_MOVE);
	dst = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(dst != MAP_FAILED);
	reg = (struct uffdio_register){
		.range = { .start = (uint64_t)(uintptr_t)dst, .len = 2 * PAGE_BYTES },
		.mode = UFFDIO_REGISTER_MODE_MISSING,
	};
	REQUIRE(!ioctl(uffd, UFFDIO_REGISTER, &reg));
	REQUIRE(reg.ioctls & (1ULL << _UFFDIO_MOVE));

	src = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(src != MAP_FAILED);
	memset(src, 0x5a, PAGE_BYTES);
	move = (struct uffdio_move){
		.dst = (uint64_t)(uintptr_t)dst,
		.src = (uint64_t)(uintptr_t)src,
		.len = 2 * PAGE_BYTES,
		.mode = 0,
	};
	move.src = move.dst;
	move.mode = UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES;
	REQUIRE(ioctl(uffd, UFFDIO_MOVE, &move) < 0 && errno == EINVAL);
	move.src = (uintptr_t)src;
	/* Only the first page has a PTE. The ioctl reports the moved prefix. */
	move.mode = 0;
	REQUIRE(ioctl(uffd, UFFDIO_MOVE, &move) < 0 && errno == EAGAIN);
	REQUIRE(move.move == (ssize_t)PAGE_BYTES);
	move.src += PAGE_BYTES;
	move.dst += PAGE_BYTES;
	move.len = PAGE_BYTES;
	REQUIRE(ioctl(uffd, UFFDIO_MOVE, &move) < 0 && errno == ENOENT);
	move.mode = UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES | UFFDIO_MOVE_MODE_DONTWAKE;
	REQUIRE(!ioctl(uffd, UFFDIO_MOVE, &move));
	REQUIRE(move.move == (ssize_t)PAGE_BYTES);
	/* A skipped hole must still accept a real page at the same address. */
	src[PAGE_BYTES] = 0x33;
	move.mode = 0;
	REQUIRE(!ioctl(uffd, UFFDIO_MOVE, &move));
	REQUIRE(move.move == (ssize_t)PAGE_BYTES && dst[PAGE_BYTES] == 0x33);
	REQUIRE(dst[0] == 0x5a && dst[PAGE_BYTES - 1] == 0x5a);
	REQUIRE(src[0] == 0 && src[PAGE_BYTES - 1] == 0);
	src[0] = 0x11;
	REQUIRE(dst[0] == 0x5a);
	dst[0] = 0x22;
	REQUIRE(src[0] == 0x11);

	/* Fault a real reader on the first page and defer only its wakeup. */
	REQUIRE(!madvise(dst, PAGE_BYTES, MADV_DONTNEED));
	memset(expected, 0x6b, sizeof(expected));
	memcpy(src, expected, sizeof(expected));
	REQUIRE(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, done));
	reader = (struct page_reader){
		.addr = dst, .expected = expected, .notify = done[1],
	};
	REQUIRE(!pthread_create(&worker, NULL, read_fault_page, &reader));
	pfd = (struct pollfd){ .fd = uffd, .events = POLLIN };
	REQUIRE(poll(&pfd, 1, 5000) == 1 && pfd.revents == POLLIN);
	REQUIRE(read(uffd, &msg, sizeof(msg)) == (ssize_t)sizeof(msg));
	REQUIRE(msg.event == UFFD_EVENT_PAGEFAULT);
	REQUIRE(msg.arg.pagefault.address == (uintptr_t)dst);
	REQUIRE(!msg.arg.pagefault.flags);

	move = (struct uffdio_move){
		.dst = (uintptr_t)dst, .src = (uintptr_t)src,
		.len = PAGE_BYTES, .mode = UFFDIO_MOVE_MODE_DONTWAKE,
	};
	/* Drain transient LRU pagevec references on either guest CPU. */
	for (unsigned int retry = 0; ; ++retry) {
		unsigned long cpu = 1UL << (retry & 1);
		unsigned long both = 3; /* two vCPUs in virt/check.sh */

		if (!ioctl(uffd, UFFDIO_MOVE, &move)) {
			if (retry)
				REQUIRE(!syscall(__NR_sched_setaffinity, 0,
						 sizeof(both), &both));
			break;
		}
		REQUIRE((errno == EBUSY || errno == EAGAIN) && retry < 8);
		REQUIRE(!syscall(__NR_sched_setaffinity, 0, sizeof(cpu), &cpu));
		usleep(1000);
	}
	REQUIRE(move.move == (ssize_t)PAGE_BYTES);
	pfd = (struct pollfd){ .fd = done[0], .events = POLLIN };
	REQUIRE(poll(&pfd, 1, 200) == 0);
	wake = (struct uffdio_range){ .start = move.dst, .len = move.len };
	REQUIRE(!ioctl(uffd, UFFDIO_WAKE, &wake));
	REQUIRE(poll(&pfd, 1, 5000) == 1 && pfd.revents == POLLIN);
	REQUIRE(!pthread_join(worker, NULL) && !reader.mismatch);
	REQUIRE(!close(done[0]) && !close(done[1]));

	REQUIRE(!ioctl(uffd, UFFDIO_UNREGISTER, &reg.range));
	REQUIRE(!munmap(dst, 2 * PAGE_BYTES) && !munmap(src, 2 * PAGE_BYTES));
	REQUIRE(!close(uffd));
}

static void test_uffd(void)
{
	test_uffd_minor();
	REQUIRE(uffd_available & UFFD_FEATURE_MOVE);
	test_uffd_move();
	puts("VIRT PHASE22 uffd_move=tested");
}

static int sys_mount(const char *source, const char *target,
		     const char *fstype, unsigned long flags, const void *data)
{
	return (int)syscall(__NR_mount, source, target, fstype, flags, data);
}

static void test_binderfs(void)
{
	static const char * const features[] = {
		"oneway_spam_detection",
		"extended_error",
		"freeze_notification",
	};
	const char *dir = "/phase22-binder";
	struct binderfs_device device;
	struct binder_version version = { 0 };
	struct binder_frozen_status_info frozen;
	struct binder_extended_error extended;
	char path[160], value[8];
	__u32 enable = 1;
	int ctl, fd, binder;
	ssize_t n;

	REQUIRE(syscall(__NR_mkdirat, (long)AT_FDCWD, dir, 0700L) == 0);
	REQUIRE(sys_mount("binder", dir, "binder", 0, "max=16") == 0);

	for (size_t i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
		snprintf(path, sizeof(path), "%s/features/%s", dir, features[i]);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		REQUIRE(fd >= 0);
		n = read(fd, value, sizeof(value));
		REQUIRE(!close(fd));
		REQUIRE(n == 2 && value[0] == '1' && value[1] == '\n');
	}

	snprintf(path, sizeof(path), "%s/binder-control", dir);
	ctl = open(path, O_RDWR | O_CLOEXEC);
	REQUIRE(ctl >= 0);
	memset(&device, 0, sizeof(device));
	snprintf(device.name, sizeof(device.name), "%s", "phase22");
	REQUIRE(!ioctl(ctl, BINDER_CTL_ADD, &device));
	REQUIRE(!strcmp(device.name, "phase22"));
	REQUIRE(!close(ctl));

	snprintf(path, sizeof(path), "%s/%s", dir, device.name);
	binder = open(path, O_RDWR | O_CLOEXEC);
	REQUIRE(binder >= 0);
	REQUIRE(!ioctl(binder, BINDER_VERSION, &version));
	REQUIRE(version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION);
	REQUIRE(!ioctl(binder, BINDER_ENABLE_ONEWAY_SPAM_DETECTION, &enable));
	memset(&extended, 0xff, sizeof(extended));
	REQUIRE(!ioctl(binder, BINDER_GET_EXTENDED_ERROR, &extended));
	REQUIRE(extended.id == 0 && extended.command == (__u32)BR_OK &&
		extended.param == 0);
	frozen = (struct binder_frozen_status_info){ .pid = (__u32)getpid() };
	REQUIRE(!ioctl(binder, BINDER_GET_FROZEN_INFO, &frozen));
	REQUIRE(frozen.sync_recv == 0 && frozen.async_recv == 0);
	REQUIRE(!close(binder));

	REQUIRE(syscall(__NR_umount2, dir, 0) == 0);
	REQUIRE(!rmdir(dir));
}

static void test_wireguard(void)
{
	struct {
		struct nlmsghdr nlh;
		struct genlmsghdr genl;
		unsigned char attrs[64];
	} req;
	_Alignas(8) unsigned char reply[512];
	struct sockaddr_nl nl = { .nl_family = AF_NETLINK };
	struct pollfd pfd;
	struct nlattr *attr;
	struct nlmsghdr *nlh;
	struct genlmsghdr *genl;
	int fd, remaining, step;
	bool name_seen = false, id_seen = false;
	size_t name_len = strlen(WG_GENL_NAME) + 1;
	size_t attr_len = NLA_HDRLEN + name_len;
	ssize_t n;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	REQUIRE(fd >= 0);
	REQUIRE(!bind(fd, (const struct sockaddr *)&nl, sizeof(nl)));

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = (uint32_t)(NLMSG_LENGTH(GENL_HDRLEN) +
				       NLA_ALIGN(attr_len));
	req.nlh.nlmsg_type = GENL_ID_CTRL;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.nlh.nlmsg_seq = 22;
	req.genl.cmd = CTRL_CMD_GETFAMILY;
	req.genl.version = 1;
	attr = (struct nlattr *)req.attrs;
	attr->nla_len = (uint16_t)attr_len;
	attr->nla_type = CTRL_ATTR_FAMILY_NAME;
	memcpy((unsigned char *)attr + NLA_HDRLEN, WG_GENL_NAME, name_len);

	n = sendto(fd, &req, req.nlh.nlmsg_len, 0,
		   (const struct sockaddr *)&nl, sizeof(nl));
	REQUIRE(n == (ssize_t)req.nlh.nlmsg_len);
	pfd = (struct pollfd){ .fd = fd, .events = POLLIN };
	REQUIRE(poll(&pfd, 1, 3000) == 1);
	REQUIRE(pfd.revents & POLLIN);
	n = recv(fd, reply, sizeof(reply), 0);
	REQUIRE(n > 0);

	nlh = (struct nlmsghdr *)reply;
	REQUIRE(NLMSG_OK(nlh, (size_t)n));
	REQUIRE(nlh->nlmsg_type == GENL_ID_CTRL);
	REQUIRE(nlh->nlmsg_len >= NLMSG_LENGTH(GENL_HDRLEN));
	genl = (struct genlmsghdr *)NLMSG_DATA(nlh);
	REQUIRE(genl->cmd == CTRL_CMD_NEWFAMILY);

	remaining = (int)nlh->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	attr = (struct nlattr *)((unsigned char *)genl + GENL_HDRLEN);
	while (remaining >= (int)sizeof(*attr) &&
	       attr->nla_len >= (int)sizeof(*attr) &&
	       attr->nla_len <= remaining) {
		int type = (int)(attr->nla_type & 0x3fff);
		int payload = (int)attr->nla_len - NLA_HDRLEN;
		unsigned char *data = (unsigned char *)attr + NLA_HDRLEN;

		if (type == CTRL_ATTR_FAMILY_NAME &&
		    payload >= (int)sizeof(WG_GENL_NAME) &&
		    !memcmp(data, WG_GENL_NAME, sizeof(WG_GENL_NAME)))
			name_seen = true;
		if (type == CTRL_ATTR_FAMILY_ID && payload >= 2) {
			uint16_t family;

			memcpy(&family, data, sizeof(family));
			id_seen = family >= GENL_MIN_ID && family <= GENL_MAX_ID;
		}
		step = (int)NLA_ALIGN(attr->nla_len);
		remaining -= step;
		attr = (struct nlattr *)((unsigned char *)attr + step);
	}
	REQUIRE(name_seen && id_seen);
	REQUIRE(!close(fd));
}

int phase22test(bool after_policy)
{
	pid_t child = fork();
	pid_t got;
	int status;

	if (!child) {
		alarm(30);
		REQUIRE(sysconf(_SC_PAGESIZE) == (long)PAGE_BYTES);
		if (after_policy) {
			char byte;
			int fd = syscall(__NR_memfd_create, "guest", MFD_CLOEXEC);

			REQUIRE(fd >= 0);
			REQUIRE(write(fd, "x", 1) == 1);
			REQUIRE(pread(fd, &byte, 1, 0) == -1 && errno == EACCES);
			REQUIRE(!close(fd));
			puts("VIRT PHASE22 policy=33 memfd_class=13 write=ok read=denied");
			test_uffd();
			_exit(0);
		}
		test_openat2();
		test_epoll_pwait2();
		test_statx();
		test_mremap_dontunmap();
		test_binderfs();
		test_wireguard();
		execl("/compat32", "compat32", (char *)NULL);
		_exit(126);
	}
	if (child < 0)
		return 1;
	do {
		got = waitpid(child, &status, 0);
	} while (got < 0 && errno == EINTR);
	if (got != child)
		return 1;
	return !WIFEXITED(status) || WEXITSTATUS(status);
}
