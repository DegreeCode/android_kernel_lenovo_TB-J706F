// SPDX-License-Identifier: GPL-2.0-only
/* Run last, after all ordinary tests in a disposable QEMU virt initramfs.
 * Only this private VM carries /guest.policy. Never run it on a device.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE_BYTES 4096
#define TEST_MODE (UFFD_USER_MODE_ONLY | O_CLOEXEC | O_NONBLOCK)
#define ENFORCE_FILE "/sys/fs/selinux/enforce"

_Static_assert(UFFD_USER_MODE_ONLY == 1, "unexpected user-mode fault flag");

static int text_is(const char *path, const char *expected)
{
    char data[96] = {};
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, data, sizeof(data) - 1);
    close(fd);
    return n > 0 && !strcmp(data, expected);
}

static int load_fixture(void)
{
    unsigned char buf[65536];
    struct stat st;
    int fd = open("/guest.policy", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
             (st.st_mode & 0777) == 0400 && st.st_size > 0 &&
             st.st_size <= (off_t)sizeof(buf) &&
             read(fd, buf, sizeof(buf)) == (ssize_t)st.st_size;
    close(fd);
    if (!ok)
        return -1;
    fd = open("/sys/fs/selinux/load", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    ok = write(fd, buf, st.st_size) == (ssize_t)st.st_size;
    close(fd);
    return ok ? 0 : -1;
}

static void *read_pages(void *addr)
{
    volatile unsigned char *pages = addr;
    for (unsigned i = 0; i < 2 * PAGE_BYTES; ++i)
        if (pages[i] != (i < PAGE_BYTES ? 0x65 : 0))
            return (void *)(uintptr_t)1;
    return NULL;
}

/* The worker and its mappings disappear on exit even on an error path. */
static int child(void)
{
    unsigned char source[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
    memset(source, 0x65, sizeof(source));
    if (setgroups(0, NULL) || setgid(12345) || setuid(12345) || geteuid() != 12345)
        return 1;
    if (syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK) != -1 || errno != EPERM)
        return 2;
    int fd = syscall(__NR_userfaultfd, TEST_MODE);
    if (fd < 0)
        return 3;
    struct uffdio_api api = { .api = UFFD_API };
    if (ioctl(fd, UFFDIO_API, &api) || api.api != UFFD_API ||
        !(api.ioctls & (1ULL << _UFFDIO_REGISTER)) ||
        !(api.ioctls & (1ULL << _UFFDIO_UNREGISTER)))
        return 4;
    unsigned char *p = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        return 5;
    struct uffdio_register reg = {
        .range = { .start = (uintptr_t)p, .len = 2 * PAGE_BYTES },
        .mode = UFFDIO_REGISTER_MODE_MISSING,
    };
    if (ioctl(fd, UFFDIO_REGISTER, &reg) || !(reg.ioctls & (1ULL << _UFFDIO_COPY)) ||
        !(reg.ioctls & (1ULL << _UFFDIO_ZEROPAGE)))
        return 6;
    pthread_t reader;
    if (pthread_create(&reader, NULL, read_pages, p))
        return 7;
    for (unsigned i = 0; i < 2; ++i) {
        struct uffd_msg event = {};
        struct pollfd ready = { .fd = fd, .events = POLLIN };
        uintptr_t start = (uintptr_t)(p + i * PAGE_BYTES);
        if (poll(&ready, 1, 4000) != 1 || ready.revents != POLLIN ||
            read(fd, &event, sizeof(event)) != (ssize_t)sizeof(event) ||
            event.event != UFFD_EVENT_PAGEFAULT || event.arg.pagefault.address != start)
            return 8;
        if (!i) {
            struct uffdio_copy copy = {
                .dst = start, .src = (uintptr_t)source, .len = PAGE_BYTES,
            };
            if (ioctl(fd, UFFDIO_COPY, &copy) || copy.copy != PAGE_BYTES)
                return 9;
        } else {
            struct uffdio_zeropage zero = { .range = { .start = start, .len = PAGE_BYTES } };
            if (ioctl(fd, UFFDIO_ZEROPAGE, &zero) || zero.zeropage != PAGE_BYTES)
                return 10;
        }
    }
    void *result = NULL;
    if (pthread_join(reader, &result) || result ||
        ioctl(fd, UFFDIO_UNREGISTER, &reg.range) || close(fd) ||
        munmap(p, 2 * PAGE_BYTES))
        return 11;
    return 0;
}

int uffdtest(void)
{
    const char *step = "guest";
    int st = 0;
    if (getpid() != 1 || sysconf(_SC_PAGESIZE) != PAGE_BYTES ||
        !text_is("/sys/firmware/devicetree/base/compatible", "linux,dummy-virt") ||
        !text_is(ENFORCE_FILE, "1") ||
        !text_is("/proc/sys/vm/unprivileged_userfaultfd", "0\n"))
        goto failed;
    step = "pre_policy";
    if (syscall(__NR_userfaultfd, TEST_MODE) != -1 || errno != EACCES)
        goto failed;
    step = "test_policy";
    if (load_fixture())
        goto failed;
    step = "enforcing";
    if (!text_is(ENFORCE_FILE, "1"))
        goto failed;
    step = "nonroot";
    pid_t pid = fork();
    if (pid < 0)
        goto failed;
    if (!pid) {
        alarm(12);
        int rc = child();
        if (rc)
            printf("VIRT FAIL uffd_child step=%d errno=%d\n", rc, errno);
        _exit(rc);
    }
    for (unsigned i = 0; i < 1500; ++i) {
        pid_t result = waitpid(pid, &st, WNOHANG);
        if (result == pid) {
            if (!WIFEXITED(st) || WEXITSTATUS(st))
                goto failed;
            puts("VIRT UFFD enforcing=1 before_policy=denied kernel_mode=denied copy=1 zero=1");
            return 0;
        }
        if (result < 0 && errno != EINTR)
            goto failed;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
failed:
    printf("VIRT FAIL uffd step=%s errno=%d status=%d\n", step, errno, st);
    return 1;
}
