// SPDX-License-Identifier: GPL-2.0-only
/*
 * Disposable QEMU ARM64 guest only. Called after the private guest policy
 * is loaded. Use only mappings owned by this process and user-mode faults.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __NR_mremap
#define __NR_mremap 216
#endif
#ifndef __NR_userfaultfd
#define __NR_userfaultfd 282
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif

#define PAGE_BYTES ((size_t)4096)
#define TEST_PAGES 2u
#define TEST_LEN (TEST_PAGES * PAGE_BYTES)
#define ROUNDS 64u
#define UFFD_CREATE_FLAGS (O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY)

_Static_assert(MREMAP_DONTUNMAP == 4, "mremap ABI");
_Static_assert(UFFD_USER_MODE_ONLY == 1 &&
	       UFFD_FEATURE_MINOR_SHMEM == (1 << 10) &&
	       UFFD_FEATURE_MOVE == (1 << 16) &&
	       _UFFDIO_MOVE == 5 && _UFFDIO_CONTINUE == 7, "uffd feature ABI");
_Static_assert(sizeof(struct uffdio_continue) == 32 &&
	       sizeof(struct uffdio_move) == 40, "uffd ioctl ABI");

struct mm_counts {
	atomic_uint move;
	atomic_uint cont;
	atomic_uint dontunmap;
	atomic_uint failures;
};

static struct mm_counts *active_counts;

static void stress_fail(const char *step)
{
	int err = errno;

	if (active_counts)
		atomic_fetch_add_explicit(&active_counts->failures, 1,
					  memory_order_relaxed);
	fprintf(stderr, "VIRT FAIL mmstress step=%s errno=%d\n", step, err);
	_exit(1);
}

static unsigned char byte_pattern(unsigned round, unsigned page,
				  size_t offset, unsigned tag)
{
	uint32_t v = (uint32_t)round * 0x9e3779b1u;

	v ^= (uint32_t)page * 0x85ebca6bu;
	v ^= (uint32_t)offset * 0xc2b2ae35u;
	v ^= (uint32_t)tag * 0x27d4eb2fu;
	v ^= v >> 16;
	v ^= v >> 8;
	return (unsigned char)(v | 1u);
}

static void fill_page(unsigned char *base, unsigned round, unsigned page,
		      unsigned tag)
{
	for (size_t i = 0; i < PAGE_BYTES; ++i)
		base[i] = byte_pattern(round, page, i, tag);
}

static int check_page(const unsigned char *base, unsigned round,
		      unsigned page, unsigned tag)
{
	const volatile unsigned char *p = base;

	for (size_t i = 0; i < PAGE_BYTES; ++i)
		if (p[i] != byte_pattern(round, page, i, tag))
			return 0;
	return 1;
}

static int check_zero(const unsigned char *base)
{
	const volatile unsigned char *p = base;

	for (size_t i = 0; i < PAGE_BYTES; ++i)
		if (p[i] != 0)
			return 0;
	return 1;
}

static int check_transition(const unsigned char *base, unsigned round,
			    unsigned page)
{
	const volatile unsigned char *p = base;

	for (size_t i = 0; i < PAGE_BYTES; ++i) {
		unsigned char v = p[i];

		if (v != byte_pattern(round, page, i, 0) && v != 0)
			return 0;
	}
	return 1;
}

static int new_uffd(uint64_t features, const char *step)
{
	int fd = (int)syscall(__NR_userfaultfd, (long)UFFD_CREATE_FLAGS);
	struct uffdio_api api = { .api = UFFD_API, .features = features };

	if (fd < 0)
		stress_fail(step);
	if (ioctl(fd, UFFDIO_API, &api) != 0)
		stress_fail(step);
	if ((api.features & features) != features) {
		errno = ENOTSUP;
		stress_fail(step);
	}
	return fd;
}

static void wait_event(int fd, struct uffd_msg *msg, const char *step)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	for (;;) {
		int rc = poll(&pfd, 1, 5000);

		if (rc < 0 && errno == EINTR)
			continue;
		if (rc != 1 || !(pfd.revents & POLLIN))
			stress_fail(step);
		ssize_t n = read(fd, msg, sizeof(*msg));

		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n != (ssize_t)sizeof(*msg))
			stress_fail(step);
		return;
	}
}

struct page_worker {
	unsigned char *primary;
	unsigned char *secondary;
	unsigned round;
	unsigned page;
	int mismatch;
};

static void *move_worker(void *arg)
{
	struct page_worker *w = arg;
	unsigned char *dst = w->primary + (size_t)w->page * PAGE_BYTES;
	unsigned char *src = w->secondary + (size_t)w->page * PAGE_BYTES;

	if (!check_page(dst, w->round, w->page, 0)) {
		w->mismatch = 1;
		return NULL;
	}
	if (!check_zero(src)) {
		w->mismatch = 1;
		return NULL;
	}
	fill_page(src, w->round, w->page, 1);
	if (!check_page(dst, w->round, w->page, 0)) {
		w->mismatch = 1;
		return NULL;
	}
	fill_page(dst, w->round, w->page, 2);
	if (!check_page(src, w->round, w->page, 1) ||
	    !check_page(dst, w->round, w->page, 2)) {
		w->mismatch = 1;
		return NULL;
	}
	return NULL;
}

static void move_round(unsigned round)
{
	struct page_worker workers[TEST_PAGES];
	pthread_t threads[TEST_PAGES];
	struct uffdio_register reg;
	unsigned char *src, *dst;
	uint64_t base, handled = 0;
	const uint64_t mask = (1u << TEST_PAGES) - 1u;
	int uffd;

	src = mmap(NULL, TEST_LEN, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (src == MAP_FAILED)
		stress_fail("move_mmap_src");
	dst = mmap(NULL, TEST_LEN, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (dst == MAP_FAILED)
		stress_fail("move_mmap_dst");
	for (unsigned p = 0; p < TEST_PAGES; ++p)
		fill_page(src + (size_t)p * PAGE_BYTES, round, p, 0);

	uffd = new_uffd(UFFD_FEATURE_MOVE, "move_uffd");
	reg = (struct uffdio_register){
		.range = {
			.start = (uint64_t)(uintptr_t)dst,
			.len = (uint64_t)TEST_LEN,
		},
		.mode = UFFDIO_REGISTER_MODE_MISSING,
	};
	if (ioctl(uffd, UFFDIO_REGISTER, &reg) != 0)
		stress_fail("move_register");
	if (!(reg.ioctls & (1ULL << _UFFDIO_MOVE))) {
		errno = ENOTSUP;
		stress_fail("move_ioctl_bit");
	}

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		workers[p] = (struct page_worker){
			.primary = dst,
			.secondary = src,
			.round = round,
			.page = p,
			.mismatch = 0,
		};
		if (pthread_create(&threads[p], NULL, move_worker,
				   &workers[p]) != 0)
			stress_fail("move_thread");
	}

	base = (uint64_t)(uintptr_t)dst;
	while (handled != mask) {
		struct uffd_msg msg;
		uint64_t addr, off;
		unsigned page;
		struct uffdio_move move;

		wait_event(uffd, &msg, "move_event");
		if (msg.event != UFFD_EVENT_PAGEFAULT ||
		    msg.arg.pagefault.flags != 0) {
			errno = EPROTO;
			stress_fail("move_event_content");
		}
		addr = msg.arg.pagefault.address;
		if (addr < base || addr >= base + (uint64_t)TEST_LEN) {
			errno = EINVAL;
			stress_fail("move_event_range");
		}
		off = addr - base;
		if (off % (uint64_t)PAGE_BYTES) {
			errno = EINVAL;
			stress_fail("move_event_align");
		}
		page = (unsigned)(off / (uint64_t)PAGE_BYTES);
		if (handled & (1u << page)) {
			errno = EPROTO;
			stress_fail("move_event_duplicate");
		}
		move = (struct uffdio_move){
			.dst = addr,
			.src = (uint64_t)(uintptr_t)(src + (size_t)off),
			.len = (uint64_t)PAGE_BYTES,
			.mode = 0,
		};
		/*
		 * An intervening migration can leave a temporary reference
		 * on the allocating CPU's LRU pagevec. MOVE drains the local
		 * pagevec. Retry on each guest CPU without accepting a COPY
		 * or a partial move in place of the requested transfer.
		 */
		for (unsigned retry = 0; ; ++retry) {
			unsigned long cpu = 1UL << (retry & 1);

			if (!ioctl(uffd, UFFDIO_MOVE, &move)) {
				unsigned long both = 3; /* two vCPUs in virt/check.sh */

				if (retry && syscall(__NR_sched_setaffinity, 0,
						     sizeof(both), &both))
					stress_fail("restore_affinity");
				break;
			}
			if ((errno != EBUSY && errno != EAGAIN) || retry == 8)
				stress_fail("move_ioctl");
			if (syscall(__NR_sched_setaffinity, 0, sizeof(cpu), &cpu))
				stress_fail("move_affinity");
			usleep(1000);
		}
		if (move.move != (int64_t)PAGE_BYTES) {
			errno = EIO;
			stress_fail("move_count");
		}
		handled |= 1u << page;
	}

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		if (pthread_join(threads[p], NULL) != 0)
			stress_fail("move_join");
		if (workers[p].mismatch) {
			errno = EIO;
			stress_fail("move_data");
		}
	}
	{
		struct uffdio_range range = {
			.start = (uint64_t)(uintptr_t)dst,
			.len = (uint64_t)TEST_LEN,
		};

		if (ioctl(uffd, UFFDIO_UNREGISTER, &range) != 0)
			stress_fail("move_unregister");
	}
	if (close(uffd) != 0)
		stress_fail("move_close_uffd");
	if (munmap(src, TEST_LEN) != 0)
		stress_fail("move_munmap_src");
	if (munmap(dst, TEST_LEN) != 0)
		stress_fail("move_munmap_dst");
}

static void *continue_worker(void *arg)
{
	struct page_worker *w = arg;
	unsigned char *page = w->primary + (size_t)w->page * PAGE_BYTES;

	if (!check_page(page, w->round, w->page, 0)) {
		w->mismatch = 1;
		return NULL;
	}
	fill_page(page, w->round, w->page, 1);
	if (!check_page(page, w->round, w->page, 1)) {
		w->mismatch = 1;
		return NULL;
	}
	return NULL;
}

static void continue_round(unsigned round)
{
	struct page_worker workers[TEST_PAGES];
	pthread_t threads[TEST_PAGES];
	struct uffdio_register reg;
	unsigned char *map;
	uint64_t base, handled = 0;
	const uint64_t mask = (1u << TEST_PAGES) - 1u;
	int uffd;

	map = mmap(NULL, TEST_LEN, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		stress_fail("continue_mmap");
	for (unsigned p = 0; p < TEST_PAGES; ++p)
		fill_page(map + (size_t)p * PAGE_BYTES, round, p, 0);
	if (madvise(map, TEST_LEN, MADV_DONTNEED) != 0)
		stress_fail("continue_madvise");

	uffd = new_uffd(UFFD_FEATURE_MISSING_SHMEM |
			UFFD_FEATURE_MINOR_SHMEM, "continue_uffd");
	reg = (struct uffdio_register){
		.range = {
			.start = (uint64_t)(uintptr_t)map,
			.len = (uint64_t)TEST_LEN,
		},
		.mode = UFFDIO_REGISTER_MODE_MINOR,
	};
	if (ioctl(uffd, UFFDIO_REGISTER, &reg) != 0)
		stress_fail("continue_register");
	if (!(reg.ioctls & (1ULL << _UFFDIO_CONTINUE))) {
		errno = ENOTSUP;
		stress_fail("continue_ioctl_bit");
	}

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		workers[p] = (struct page_worker){
			.primary = map,
			.secondary = NULL,
			.round = round,
			.page = p,
			.mismatch = 0,
		};
		if (pthread_create(&threads[p], NULL, continue_worker,
				   &workers[p]) != 0)
			stress_fail("continue_thread");
	}

	base = (uint64_t)(uintptr_t)map;
	while (handled != mask) {
		struct uffd_msg msg;
		uint64_t addr, off;
		unsigned page;
		struct uffdio_continue cont;

		wait_event(uffd, &msg, "continue_event");
		if (msg.event != UFFD_EVENT_PAGEFAULT ||
		    msg.arg.pagefault.flags != UFFD_PAGEFAULT_FLAG_MINOR) {
			errno = EPROTO;
			stress_fail("continue_event_content");
		}
		addr = msg.arg.pagefault.address;
		if (addr < base || addr >= base + (uint64_t)TEST_LEN) {
			errno = EINVAL;
			stress_fail("continue_event_range");
		}
		off = addr - base;
		if (off % (uint64_t)PAGE_BYTES) {
			errno = EINVAL;
			stress_fail("continue_event_align");
		}
		page = (unsigned)(off / (uint64_t)PAGE_BYTES);
		if (handled & (1u << page)) {
			errno = EPROTO;
			stress_fail("continue_event_duplicate");
		}
		cont = (struct uffdio_continue){
			.range = {
				.start = addr,
				.len = (uint64_t)PAGE_BYTES,
			},
			.mode = 0,
		};
		if (ioctl(uffd, UFFDIO_CONTINUE, &cont) != 0)
			stress_fail("continue_ioctl");
		if (cont.mapped != (int64_t)PAGE_BYTES) {
			errno = EIO;
			stress_fail("continue_count");
		}
		handled |= 1u << page;
	}

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		if (pthread_join(threads[p], NULL) != 0)
			stress_fail("continue_join");
		if (workers[p].mismatch) {
			errno = EIO;
			stress_fail("continue_data");
		}
		if (!check_page(map + (size_t)p * PAGE_BYTES,
				round, p, 1)) {
			errno = EIO;
			stress_fail("continue_shared_data");
		}
	}
	{
		struct uffdio_range range = {
			.start = (uint64_t)(uintptr_t)map,
			.len = (uint64_t)TEST_LEN,
		};

		if (ioctl(uffd, UFFDIO_UNREGISTER, &range) != 0)
			stress_fail("continue_unregister");
	}
	if (close(uffd) != 0)
		stress_fail("continue_close_uffd");
	if (munmap(map, TEST_LEN) != 0)
		stress_fail("continue_munmap");
}

static void *do_mremap(void *addr, size_t old_len, size_t new_len,
		       unsigned long flags, void *new_addr)
{
	long rc;

	errno = 0;
	rc = syscall(__NR_mremap, (long)(uintptr_t)addr, (long)old_len,
		     (long)new_len, (long)flags, (long)(uintptr_t)new_addr);
	if (rc == -1)
		return MAP_FAILED;
	return (void *)(uintptr_t)rc;
}

struct remap_state {
	atomic_uint started;
	atomic_uint done;
	atomic_uint abort;
};

struct remap_worker {
	unsigned char *src;
	unsigned char *dst;
	unsigned round;
	unsigned page;
	struct remap_state *state;
	int mismatch;
};

static void *dontunmap_worker(void *arg)
{
	struct remap_worker *w = arg;
	struct remap_state *state = w->state;
	unsigned char *src = w->src + (size_t)w->page * PAGE_BYTES;
	unsigned char *dst;
	volatile unsigned char first = src[0];

	(void)first;
	atomic_fetch_add_explicit(&state->started, 1, memory_order_release);
	for (unsigned iter = 0; iter < 256; ++iter) {
		if (atomic_load_explicit(&state->done, memory_order_acquire))
			goto done;
		if (!check_transition(src, w->round, w->page)) {
			w->mismatch = 1;
			return NULL;
		}
	}
	while (!atomic_load_explicit(&state->done, memory_order_acquire))
		usleep(1000);
done:
	if (atomic_load_explicit(&state->abort, memory_order_acquire))
		return NULL;
	dst = w->dst;
	if (!dst) {
		w->mismatch = 1;
		return NULL;
	}
	dst += (size_t)w->page * PAGE_BYTES;
	if (!check_zero(src) ||
	    !check_page(dst, w->round, w->page, 0)) {
		w->mismatch = 1;
		return NULL;
	}
	fill_page(src, w->round, w->page, 1);
	if (!check_page(dst, w->round, w->page, 0)) {
		w->mismatch = 1;
		return NULL;
	}
	fill_page(dst, w->round, w->page, 2);
	if (!check_page(src, w->round, w->page, 1) ||
	    !check_page(dst, w->round, w->page, 2)) {
		w->mismatch = 1;
		return NULL;
	}
	return NULL;
}

static void dontunmap_round(unsigned round)
{
	struct remap_state state;
	struct remap_worker workers[TEST_PAGES];
	pthread_t threads[TEST_PAGES];
	unsigned char *src, *dst;

	atomic_init(&state.started, 0);
	atomic_init(&state.done, 0);
	atomic_init(&state.abort, 0);
	src = mmap(NULL, TEST_LEN, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (src == MAP_FAILED)
		stress_fail("dontunmap_mmap");
	for (unsigned p = 0; p < TEST_PAGES; ++p)
		fill_page(src + (size_t)p * PAGE_BYTES, round, p, 0);

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		workers[p] = (struct remap_worker){
			.src = src,
			.dst = NULL,
			.round = round,
			.page = p,
			.state = &state,
			.mismatch = 0,
		};
		if (pthread_create(&threads[p], NULL, dontunmap_worker,
				   &workers[p]) != 0)
			stress_fail("dontunmap_thread");
	}
	for (unsigned i = 0; i < 5000; ++i) {
		if (atomic_load_explicit(&state.started,
					 memory_order_acquire) == TEST_PAGES)
			break;
		if (i == 4999) {
			errno = ETIMEDOUT;
			stress_fail("dontunmap_start");
		}
		usleep(1000);
	}

	dst = do_mremap(src, TEST_LEN, TEST_LEN,
			MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
	if (dst == MAP_FAILED) {
		atomic_store_explicit(&state.abort, 1, memory_order_release);
		atomic_store_explicit(&state.done, 1, memory_order_release);
		for (unsigned p = 0; p < TEST_PAGES; ++p)
			(void)pthread_join(threads[p], NULL);
		stress_fail("dontunmap_remap");
	}
	if (dst == src || ((uintptr_t)dst & (PAGE_BYTES - 1))) {
		atomic_store_explicit(&state.abort, 1, memory_order_release);
		atomic_store_explicit(&state.done, 1, memory_order_release);
		for (unsigned p = 0; p < TEST_PAGES; ++p)
			(void)pthread_join(threads[p], NULL);
		errno = EINVAL;
		stress_fail("dontunmap_addr");
	}
	for (unsigned p = 0; p < TEST_PAGES; ++p)
		workers[p].dst = dst;
	atomic_store_explicit(&state.done, 1, memory_order_release);

	for (unsigned p = 0; p < TEST_PAGES; ++p) {
		if (pthread_join(threads[p], NULL) != 0)
			stress_fail("dontunmap_join");
		if (workers[p].mismatch) {
			errno = EIO;
			stress_fail("dontunmap_data");
		}
	}
	if (munmap(src, TEST_LEN) != 0)
		stress_fail("dontunmap_munmap_src");
	if (munmap(dst, TEST_LEN) != 0)
		stress_fail("dontunmap_munmap_dst");
}

static void run_stress(struct mm_counts *counts)
{
	active_counts = counts;
	if (sysconf(_SC_PAGESIZE) != (long)PAGE_BYTES) {
		errno = EINVAL;
		stress_fail("pagesize");
	}
	for (unsigned round = 0; round < ROUNDS; ++round) {
		move_round(round);
		atomic_fetch_add_explicit(&counts->move, 1,
					  memory_order_relaxed);
	}
	for (unsigned round = 0; round < ROUNDS; ++round) {
		continue_round(round);
		atomic_fetch_add_explicit(&counts->cont, 1,
					  memory_order_relaxed);
	}
	for (unsigned round = 0; round < ROUNDS; ++round) {
		dontunmap_round(round);
		atomic_fetch_add_explicit(&counts->dontunmap, 1,
					  memory_order_relaxed);
	}
}

static int wait_child(pid_t pid, int *status, unsigned polls)
{
	for (unsigned i = 0; i < polls; ++i) {
		pid_t got = waitpid(pid, status, WNOHANG);

		if (got == pid)
			return 1;
		if (got < 0 && errno != EINTR)
			return 0;
		usleep(10000);
	}
	return 0;
}

static void print_summary(unsigned move, unsigned cont,
			  unsigned dontunmap, unsigned failures)
{
	printf("VIRT MMSTRESS move=%u continue=%u dontunmap=%u total=%u failures=%u\n",
	       move, cont, dontunmap, move + cont + dontunmap, failures);
}

int mmstress(void)
{
	struct mm_counts *counts;
	pid_t pid;
	int status = 0;
	int reaped, timed_out = 0;
	unsigned move, cont, dontunmap, failures;
	int ok;

	counts = mmap(NULL, sizeof(*counts), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (counts == MAP_FAILED) {
		print_summary(0, 0, 0, 1);
		return 1;
	}
	atomic_init(&counts->move, 0);
	atomic_init(&counts->cont, 0);
	atomic_init(&counts->dontunmap, 0);
	atomic_init(&counts->failures, 0);

	pid = fork();
	if (pid < 0) {
		(void)munmap(counts, sizeof(*counts));
		print_summary(0, 0, 0, 1);
		return 1;
	}
	if (!pid) {
		(void)alarm(90);
		run_stress(counts);
		_exit(0);
	}

	reaped = wait_child(pid, &status, 9000);
	if (!reaped) {
		timed_out = 1;
		(void)kill(pid, SIGKILL);
		reaped = wait_child(pid, &status, 1000);
	}
	move = atomic_load_explicit(&counts->move, memory_order_relaxed);
	cont = atomic_load_explicit(&counts->cont, memory_order_relaxed);
	dontunmap = atomic_load_explicit(&counts->dontunmap,
					  memory_order_relaxed);
	failures = atomic_load_explicit(&counts->failures,
					memory_order_relaxed);
	ok = reaped && !timed_out && WIFEXITED(status) &&
	     WEXITSTATUS(status) == 0 && failures == 0;
	if (!ok && !failures)
		failures = 1;
	print_summary(move, cont, dontunmap, failures);
	(void)munmap(counts, sizeof(*counts));
	return ok ? 0 : 1;
}
