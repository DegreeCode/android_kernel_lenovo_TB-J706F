// SPDX-License-Identifier: GPL-2.0-only
/* Disposable QEMU virt guest. All fixed moves stay in our own reservation. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE_BYTES ((size_t)4096)
#define PMD_BYTES (512 * PAGE_BYTES)
#define PUD_BYTES (512 * PMD_BYTES)
#define RESERVE_FLAGS (MAP_ANONYMOUS | MAP_NORESERVE)

#ifndef J706F_HEADLESS
/* The FCM 7 development profile uses BOOT_AUDIT=y. Data preservation
 * alone would also succeed with the unmodified PTE-by-PTE implementation.
 */
struct counts {
    unsigned long long pmd;
    unsigned long long pud;
};

static int counters(struct counts *c)
{
    FILE *f = fopen("/proc/vmstat", "r");
    if (!f)
        return -1;
    char line[128];
    int pmd = 0, pud = 0;
    while (fgets(line, sizeof(line), f)) {
        pmd |= sscanf(line, "mremap_pmd %llu", &c->pmd) == 1;
        pud |= sscanf(line, "mremap_pud %llu", &c->pud) == 1;
    }
    int ok = pmd && pud && !ferror(f);
    fclose(f);
    return ok ? 0 : -1;
}

#endif

/* Visit the first and last words of every page, or of every 2 MiB
 * interval for the sparse 1 GiB mapping. Each interval is distinct.
 */
static int pattern(unsigned char *base, size_t length, unsigned tag, int write_data)
{
    size_t stride = length == PUD_BYTES ? PMD_BYTES : PAGE_BYTES;
    for (size_t pos = 0; pos < length; pos += stride) {
        volatile uint32_t *first = (volatile uint32_t *)(base + pos);
        volatile uint32_t *last = first + stride / sizeof(*first) - 1;
        uint32_t value = (tag << 24) | (uint32_t)(pos / stride);
        if (write_data) {
            *first = value;
            *last = ~value;
        }
        if (*first != value || *last != ~value)
            return 1;
    }
    return 0;
}

static int hole(void *addr)
{
    unsigned char vec;
    return syscall(__NR_mincore, addr, PAGE_BYTES, &vec) == -1 && errno == ENOMEM;
}

static int child_move(unsigned char *src, unsigned char *dst, size_t length)
{
    /* copy_page_range() can omit shmem PTEs at fork. Fault the source
     * into this child's page tables before demanding a real PMD move.
     */
    if (pattern(src, length, 1, 0))
        return 9;
    if (mremap(src, length, length, MREMAP_MAYMOVE | MREMAP_FIXED, dst) != dst)
        return 1;
    if (!hole(src) || !hole(src + length - PAGE_BYTES))
        return 2;
    if (pattern(dst, length, 1, 0))
        return 3;
    if (length == PUD_BYTES && dst[PMD_BYTES / 2] != 0)
        return 4;
    if (pattern(dst, length, 2, 1))
        return 5;
    if (mmap(src, length, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_FIXED | RESERVE_FLAGS, -1, 0) != src)
        return 6;
    if (src[0] || src[length - 1] || pattern(src, length, 3, 1) ||
        pattern(dst, length, 2, 0))
        return 7;
    if (src[-1] != 11 || src[length] != 12 || dst[-1] != 21 || dst[length] != 22)
        return 8;
    return 0;
}

static int trial(const char *name, size_t span, int shared, int shifted)
{
    size_t length = shifted ? 2 * span + 3 * PAGE_BYTES : span;
    size_t gap = shifted ? 3 * span : 2 * span;
    size_t bytes = span + 2 * gap;
#ifndef J706F_HEADLESS
    struct counts before = {0}, after = {0};
#endif
    int step = 10;
    unsigned char *base = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | RESERVE_FLAGS, -1, 0);
    if (base == MAP_FAILED)
        goto finish;
    /* Leave at least one page on both sides of each interval. Different
     * source/destination offsets also exercise partial page-table moves.
     */
    unsigned char *low = base + span - ((uintptr_t)base & (span - 1));
    unsigned char *src = low + (shifted ? PAGE_BYTES : 0);
    unsigned char *dst = low + gap + (shifted ? 2 * PAGE_BYTES : 0);
    if (shared) {
        unsigned char *tmp = dst;
        dst = src;
        src = tmp;
    }
    step = 11;
    if (mprotect(src - PAGE_BYTES, length + 2 * PAGE_BYTES, PROT_READ | PROT_WRITE) ||
        mprotect(dst - PAGE_BYTES, PAGE_BYTES, PROT_READ | PROT_WRITE) ||
        mprotect(dst + length, PAGE_BYTES, PROT_READ | PROT_WRITE))
        goto finish;
    if (shared && mmap(src, length, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_FIXED | RESERVE_FLAGS, -1, 0) != src)
        goto finish;
    src[-1] = 11;
    src[length] = 12;
    dst[-1] = 21;
    dst[length] = 22;
    step = 12;
    if (pattern(src, length, 1, 1))
        goto finish;
#ifndef J706F_HEADLESS
    step = 17;
    if (counters(&before))
        goto finish;
#endif
    step = 13;
    pid_t pid = fork();
    if (pid < 0)
        goto finish;
    if (!pid) {
        alarm(20);
        _exit(child_move(src, dst, length));
    }
    int status;
    pid_t got;
    do {
        got = waitpid(pid, &status, 0);
    } while (got < 0 && errno == EINTR);
    step = 14;
    if (got != pid || !WIFEXITED(status))
        goto finish;
    step = WEXITSTATUS(status);
    /* The child's writes stay private after COW and propagate for shmem. */
    if (!step && pattern(src, length, shared ? 2 : 1, 0))
        step = 15;
#ifndef J706F_HEADLESS
    if (!step) {
        if (counters(&after) || after.pmd < before.pmd || after.pud < before.pud) {
            step = 18;
            goto finish;
        }
        unsigned long long pmd = after.pmd - before.pmd;
        unsigned long long pud = after.pud - before.pud;
        printf("VIRT MREMAP %s pmd=%llu pud=%llu\n", name, pmd, pud);
        if (shifted ? (pmd || pud) : !(span == PUD_BYTES ? pud : pmd))
            step = 19;
    }
#endif
finish:
    if (base != MAP_FAILED && munmap(base, bytes) && !step)
        step = 16;
    printf("VIRT %s mremap_%s step=%d\n", step ? "FAIL" : "PASS", name, step);
    return step != 0;
}

int movetest(void)
{
    if (getpid() != 1 || sysconf(_SC_PAGESIZE) != 4096)
        return 1;
    int fd = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 1;
    char board[64] = {0};
    ssize_t n = read(fd, board, sizeof(board) - 1);
    close(fd);
    if (n <= 0 || strcmp(board, "linux,dummy-virt"))
        return 1;
    int failed = trial("pmd_private", PMD_BYTES, 0, 0);
    if (sizeof(void *) == 8)
        failed |= trial("pud_sparse", PUD_BYTES, 0, 0);
    failed |= trial("pmd_shmem", PMD_BYTES, 1, 0);
    failed |= trial("shifted", PMD_BYTES, 0, 1);
    return failed;
}
