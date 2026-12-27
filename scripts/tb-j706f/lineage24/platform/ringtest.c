// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 QEMU guest only. Execute the platform test via TEST_RUN. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ringtest-object.h"

_Static_assert(sizeof(struct bpf_insn) == 8, "unexpected instruction width");
_Static_assert(sizeof(unsigned long) == 8, "requires a 64-bit guest");

static int is_ring_guest(void)
{
    char dt[128] = {};
    if (getpid() != 1)
        return 0;
    int fd = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, dt, sizeof(dt) - 1);
    close(fd);
    return n > 0 && strcmp(dt, "linux,dummy-virt") == 0;
}

int ringtest(void)
{
    if (!is_ring_guest() || sysconf(_SC_PAGESIZE) != 4096)
        return 1;
    const size_t page = 4096;
    unsigned long *consumer = MAP_FAILED;
    unsigned long *producer = MAP_FAILED;
    int fd = -1, prog = -1, rc = 1;
    const char *step = "map_create";
    struct bpf_insn insns[sizeof(ring_code) / sizeof(struct bpf_insn)];
    union bpf_attr a = {};
    a.map_type = RING_MAP_TYPE;
    a.max_entries = RING_MAP_BYTES;
    fd = (int)syscall(__NR_bpf, BPF_MAP_CREATE, &a, sizeof(a));
    if (fd < 0)
        goto out;

    step = "consumer_map";
    consumer = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (consumer == MAP_FAILED)
        goto out;
    step = "producer_map";
    producer = mmap(NULL, page * 3, PROT_READ, MAP_SHARED, fd, (off_t)page);
    if (producer == MAP_FAILED)
        goto out;

    /* Only one ELF relocation is permitted, the reference to test_ringbuf. */
    step = "load";
    memcpy(insns, ring_code, sizeof(insns));
    insns[RING_RELOC_INDEX].src_reg = BPF_PSEUDO_MAP_FD;
    insns[RING_RELOC_INDEX].imm = fd;
    memset(&a, 0, sizeof(a));
    a.prog_type = BPF_PROG_TYPE_SOCKET_FILTER;
    a.insns = (uintptr_t)insns;
    a.insn_cnt = sizeof(insns) / sizeof(*insns);
    a.license = (uintptr_t)"Apache 2.0";
    prog = (int)syscall(__NR_bpf, BPF_PROG_LOAD, &a, sizeof(a));
    if (prog < 0)
        goto out;
    /* 257 records force a wrap of the 4096-byte data area. */
    uint8_t packet[128] = { [12] = 8 };
    const uint8_t *data = (const uint8_t *)producer + page;
    for (unsigned i = 0; i < 257; i++) {
        step = "test_run";
        memset(&a, 0, sizeof(a));
        a.test.prog_fd = prog;
        a.test.data_size_in = sizeof(packet);
        a.test.data_in = (uintptr_t)packet;
        a.test.repeat = 1;
        if (syscall(__NR_bpf, BPF_PROG_TEST_RUN, &a, sizeof(a)))
            goto out;
        step = "record";
        errno = 0;
        unsigned long pos = 16UL * i;
        if (a.test.retval || __atomic_load_n(consumer, __ATOMIC_ACQUIRE) != pos ||
            __atomic_load_n(producer, __ATOMIC_ACQUIRE) != pos + 16)
            goto out;
        const uint8_t *record = data + (pos % page);
        uint32_t len = __atomic_load_n((const uint32_t *)record, __ATOMIC_ACQUIRE);
        if (len != sizeof(uint64_t))
            goto out;
        uint64_t received;
        memcpy(&received, record + 8, sizeof(received));
        if (received != 12345 || memcmp(record, record + page, 16))
            goto out;
        __atomic_store_n(consumer, pos + 16, __ATOMIC_RELEASE);
    }
    printf("VIRT PLATFORM skfilter_ringbuf_test records=257 wrap=ok\n");
    rc = 0;
out:
    if (rc)
        printf("VIRT FAIL ringbuf_stage=%s errno=%d\n", step, errno);
    if (prog >= 0)
        close(prog);
    if (producer != MAP_FAILED)
        munmap(producer, 3 * page);
    if (consumer != MAP_FAILED)
        munmap(consumer, page);
    if (fd >= 0)
        close(fd);
    return rc;
}
