// SPDX-License-Identifier: GPL-2.0-only
/* Functional checks for anonymous maps created and owned by this process.
 * Never attaches or loads programs, opens a pinned object or accesses a device.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(cond) do { if (!(cond)) {                                \
	fprintf(stderr, "check failed at line %d (errno %d)\n",          \
		__LINE__, errno);                                           \
	return 1;                                                         \
} } while (0)

static int new_array(__u32 kind, __u32 count, __u32 flags)
{
	union bpf_attr attr = {};

	attr.map_type = kind;
	attr.key_size = sizeof(__u32);
	attr.value_size = sizeof(__u64);
	attr.max_entries = count;
	attr.map_flags = flags;
	return syscall(__NR_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
}

static int element(int fd, int op, __u32 index, __u64 *value)
{
	union bpf_attr attr = {};

	attr.map_fd = fd;
	attr.key = (uintptr_t)&index;
	attr.value = (uintptr_t)value;
	return syscall(__NR_bpf, op, &attr, sizeof(attr));
}

int maptest(void)
{
	const long page_size = sysconf(_SC_PAGESIZE);
	const __u32 flags = BPF_F_MMAPABLE;
	const int rw = PROT_READ | PROT_WRITE;
	const __u32 last = page_size / sizeof(__u64);
	int fd, event[2], status;
	__u64 *both, *second, *ro;
	__u64 value;
	size_t i;
	pid_t child;

	REQUIRE(page_size > 0 && page_size % sizeof(value) == 0);
	fd = new_array(BPF_MAP_TYPE_ARRAY, last + 1, flags);
	if (fd < 0 && (errno == EACCES || errno == EPERM || errno == ENOSYS))
		return 4;
	REQUIRE(fd >= 0);
	REQUIRE(mmap(NULL, page_size, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED);
	REQUIRE(mmap(NULL, page_size, PROT_EXEC, MAP_SHARED, fd, 0) == MAP_FAILED);
	REQUIRE(mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 2 * page_size)
		== MAP_FAILED);
	REQUIRE(mmap(NULL, 3 * page_size, PROT_READ, MAP_SHARED, fd, 0)
		== MAP_FAILED);
	both = mmap(NULL, 2 * page_size, rw, MAP_SHARED, fd, 0);
	REQUIRE(both != MAP_FAILED);
	for (i = 0; i < 2 * last; ++i)
		REQUIRE(both[i] == 0);
	second = mmap(NULL, page_size, rw, MAP_SHARED, fd, page_size);
	REQUIRE(second != MAP_FAILED);
	value = 17;
	REQUIRE(!element(fd, BPF_MAP_UPDATE_ELEM, last, &value));
	REQUIRE(second[0] == 17 && both[last] == 17);
	both[0] = 41;
	value = 0;
	REQUIRE(!element(fd, BPF_MAP_LOOKUP_ELEM, 0, &value) && value == 41);
	REQUIRE(!munmap(second, page_size));
	ro = mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0);
	REQUIRE(ro != MAP_FAILED && ro[0] == 41);
	REQUIRE(mprotect(ro, page_size, rw) == -1);
	REQUIRE(mprotect(ro, page_size, PROT_EXEC) == -1);
	REQUIRE(!close(fd));
	REQUIRE(!munmap(ro, page_size));
	REQUIRE(!pipe(event));
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		char ch;

		close(event[1]);
		if (read(event[0], &ch, 1) != 1)
			_exit(1);
		_exit(both[0] == 41 && both[last] == 17 ? 0 : 1);
	}

	close(event[0]);
	REQUIRE(!munmap(both, 2 * page_size));
	REQUIRE(write(event[1], "x", 1) == 1);
	close(event[1]);
	REQUIRE(waitpid(child, &status, 0) == child);
	REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	REQUIRE(new_array(BPF_MAP_TYPE_PERCPU_ARRAY, 1, flags) == -1 &&
		errno == EINVAL);
	fd = new_array(BPF_MAP_TYPE_ARRAY, 1, 0);
	REQUIRE(fd >= 0);
	REQUIRE(mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED);
	REQUIRE(!close(fd));

	fd = new_array(BPF_MAP_TYPE_ARRAY, 1, flags | BPF_F_RDONLY_PROG);
	REQUIRE(fd >= 0);
	REQUIRE(mmap(NULL, page_size, rw, MAP_SHARED, fd, 0) == MAP_FAILED);
	ro = mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0);
	REQUIRE(ro != MAP_FAILED && ro[0] == 0);
	REQUIRE(!munmap(ro, page_size));
	REQUIRE(!close(fd));

	fd = new_array(BPF_MAP_TYPE_ARRAY, 1, flags | BPF_F_RDONLY);
	REQUIRE(fd >= 0);
	ro = mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0);
	REQUIRE(ro != MAP_FAILED && ro[0] == 0);
	REQUIRE(mprotect(ro, page_size, rw) == -1);
	REQUIRE(!munmap(ro, page_size));
	REQUIRE(!close(fd));
	puts("PASS BPF ARRAY mmap geometry, permissions and lifetime");
	return 0;
}
