// SPDX-License-Identifier: GPL-2.0-only
/* Private ARM64 virt init only. No persistent pins or Android device access. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define N(a) (sizeof(a) / sizeof((a)[0]))
#define TEST_GROUP "/sys/fs/cgroup/test-peer/j706f"

struct image {
    const char *name;
    const unsigned char *btf;
    size_t size;
};

struct mapping {
    const char *name;
    uint32_t image, type, keysize, valsize, entries, flags, key_tid, value_tid;
};

struct fixup {
    uint32_t index, map;
};

struct program {
    const char *name;
    uint32_t image, type, expected, func_tid;
    const unsigned char *code;
    size_t bytes;
    const struct fixup *rel;
    size_t rel_count;
    const char *symbol;
    const struct bpf_line_info *lines;
    uint32_t line_count;
};

#include "object-fixture.h"

_Static_assert(sizeof(struct bpf_insn) == 8, "instruction size");
_Static_assert(sizeof(struct bpf_line_info) == 16, "BTF line record size");
_Static_assert(sizeof(void *) == 8, "64 bit guest");
_Static_assert(N(programs) == 27 && N(mappings) == 44 && N(images) == 2, "object inventory");

extern int test_traffic(const char *subgroup, int (*map_fd)(const char *));
static int map_fds[N(mappings)];
static char diagnostics[1U << 20];

static int bpf(enum bpf_cmd cmd, union bpf_attr *a)
{
    return (int)syscall(__NR_bpf, cmd, a, sizeof(*a));
}

static int guest_only(void)
{
    char dt[256] = {};
    if (getpid() != 1 || sysconf(_SC_PAGESIZE) != 4096)
        return 0;
    int fd = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t count = read(fd, dt, sizeof(dt) - 1);
    close(fd);
    return count > 0 && !strcmp(dt, "linux,dummy-virt");
}

static int netd_map_fd(const char *name)
{
    for (size_t i = 0; i < N(mappings); ++i)
        if (mappings[i].image == 1 && !strcmp(name, mappings[i].name))
            return map_fds[i];
    errno = ENOENT;
    return -1;
}

static int query_matches(int cg, uint32_t hook, uint32_t want)
{
    uint32_t id = 0;
    union bpf_attr attr = {};
    attr.query.target_fd = cg;
    attr.query.attach_type = hook;
    attr.query.prog_ids = (uintptr_t)&id;
    attr.query.prog_cnt = 1;
    if (bpf(BPF_PROG_QUERY, &attr) < 0)
        return -1;
    if (attr.query.prog_cnt == (want != 0) && id == want)
        return 0;
    errno = EPROTO;
    return -1;
}

static int info(int fd, void *result, size_t size)
{
    union bpf_attr attr = {};
    attr.info.bpf_fd = fd;
    attr.info.info_len = size;
    attr.info.info = (uintptr_t)result;
    return bpf(BPF_OBJ_GET_INFO_BY_FD, &attr);
}

static int create_types(const struct image *image)
{
    union bpf_attr attr = {};
    diagnostics[0] = 0;
    attr.btf = (uintptr_t)image->btf;
    attr.btf_size = image->size;
    attr.btf_log_buf = (uintptr_t)diagnostics;
    attr.btf_log_size = sizeof(diagnostics);
    attr.btf_log_level = 1;
    return bpf(BPF_BTF_LOAD, &attr);
}

static int create_map(const struct mapping *spec, int btf)
{
    union bpf_attr attr = {};
    attr.map_type = spec->type;
    attr.key_size = spec->keysize;
    attr.value_size = spec->valsize;
    attr.max_entries = spec->entries;
    attr.map_flags = spec->flags;
    /* libbpf uses FEAT_PROG_NAME and supplies btf_fd even for ringbuf.
     * The manual offload backend omits names on actual 4.14 kernels.
     */
    if (spec->image == 1)
        strlcpy(attr.map_name, spec->name, sizeof(attr.map_name));
    if (spec->image == 1 || spec->value_tid) {
        attr.btf_fd = btf;
        attr.btf_key_type_id = spec->key_tid;
        attr.btf_value_type_id = spec->value_tid;
    }
    int fd = bpf(BPF_MAP_CREATE, &attr);
    if (fd < 0)
        return -1;
    /* NetBpfLoad::mapMatchesExpectations compares the permanent kernel
     * flags. DEVMAP_HASH becomes program-read-only on creation.
     */
    uint32_t flags = spec->flags;
    if (spec->type == BPF_MAP_TYPE_DEVMAP_HASH)
        flags |= BPF_F_RDONLY_PROG;
    struct bpf_map_info m = {};
    if (info(fd, &m, sizeof(m)) == 0 && m.type == spec->type && m.id &&
        m.key_size == spec->keysize && m.value_size == spec->valsize &&
        m.max_entries == spec->entries && m.map_flags == flags &&
        !memcmp(m.name, attr.map_name, sizeof(m.name)) &&
        (!spec->value_tid || (m.btf_id && m.btf_key_type_id == spec->key_tid &&
                            m.btf_value_type_id == spec->value_tid)))
        return fd;
    close(fd);
    errno = EPROTO;
    return -1;
}

static int load_program(const struct program *p, int btf)
{
    struct bpf_insn *code = malloc(p->bytes);
    if (!code)
        return -1;
    memcpy(code, p->code, p->bytes);
    for (size_t i = 0; i < p->rel_count; ++i) {
        const struct fixup *r = p->rel + i;
        if (r->index + 1 >= p->bytes / sizeof(*code) || r->map >= N(mappings) ||
            mappings[r->map].image != p->image || map_fds[r->map] < 0 ||
            code[r->index].code != (BPF_LD | BPF_DW | BPF_IMM) ||
            code[r->index].src_reg || code[r->index].imm) {
            free(code);
            errno = EINVAL;
            return -1;
        }
        code[r->index].src_reg = BPF_PSEUDO_MAP_FD;
        code[r->index].imm = map_fds[r->map];
    }
    union bpf_attr attr = {};
    attr.prog_type = p->type;
    attr.expected_attach_type = p->expected;
    attr.insns = (uintptr_t)code;
    attr.insn_cnt = p->bytes / sizeof(*code);
    attr.license = (uintptr_t)"Apache 2.0";
    struct bpf_func_info fun = { .insn_off = 0, .type_id = p->func_tid };
    if (p->func_tid) {
        strlcpy(attr.prog_name, p->symbol, sizeof(attr.prog_name));
        attr.prog_btf_fd = btf;
        attr.func_info = (uintptr_t)&fun;
        attr.func_info_cnt = 1;
        attr.func_info_rec_size = sizeof(fun);
        attr.line_info = (uintptr_t)p->lines;
        attr.line_info_cnt = p->line_count;
        attr.line_info_rec_size = sizeof(*p->lines);
    }
    /* Use the same fast path as the Android loader. A diagnostic retry
     * changes only log settings and can never convert a failure to a pass.
     */
    diagnostics[0] = 0;
    int fd = bpf(BPF_PROG_LOAD, &attr);
    int saved = errno;
    if (fd < 0) {
        attr.log_level = 1;
        attr.log_buf = (uintptr_t)diagnostics;
        attr.log_size = sizeof(diagnostics);
        int retry = bpf(BPF_PROG_LOAD, &attr);
        if (retry >= 0)
            close(retry);
    }
    free(code);
    errno = saved;
    return fd;
}

static const char *category(void)
{
    static const char *const labels[] = {
        "invalid func", "unknown func", "invalid bpf_context access", "invalid btf",
        "unsupported", "too many", "invalid access", "unreleased reference",
        "invalid read", "invalid write", "invalid indirect", "not allowed",
        "invalid mem", "func_info", "line_info", "Invalid name", "Invalid type", "Invalid arg",
        "Invalid member", "Invalid size", "Invalid offset", "Invalid section"
    };
    diagnostics[sizeof(diagnostics) - 1] = 0;
    for (size_t i = 0; i < N(labels); ++i)
        if (strcasestr(diagnostics, labels[i]))
            return labels[i];
    return diagnostics[0] ? "other" : "none";
}

static int attach_type(const struct program *p)
{
    switch (p->type) {
    case BPF_PROG_TYPE_CGROUP_SOCK:
        if (!p->expected)
            return BPF_CGROUP_INET_SOCK_CREATE;
        /* fall through */
    case BPF_PROG_TYPE_CGROUP_SKB:
    case BPF_PROG_TYPE_CGROUP_SOCK_ADDR:
    case BPF_PROG_TYPE_CGROUP_SOCKOPT:
        return (int)p->expected;
    default:
        return -1;
    }
}

int objecttest(void)
{
    int progs[N(programs)], types[N(images)];
    uint32_t ids[N(programs)] = {};
    unsigned char attached[N(programs)] = {};
    int result = 1, cg = -1, created = 0;
    unsigned active = 0;
    const char *stage = "BTF_LOAD", *name = "test";
    if (!guest_only())
        return 1;
    memset(types, 0xff, sizeof(types));
    memset(map_fds, 0xff, sizeof(map_fds));
    memset(progs, 0xff, sizeof(progs));
    for (size_t i = 0; i < N(images); ++i) {
        name = images[i].name;
        types[i] = create_types(&images[i]);
        if (types[i] < 0)
            goto out;
    }
    puts("VIRT CONNECTIVITY BTF=2");
    for (size_t i = 0; i < N(mappings); ++i) {
        name = mappings[i].name;
        stage = "MAP_CREATE";
        map_fds[i] = create_map(&mappings[i], types[mappings[i].image]);
        if (map_fds[i] < 0)
            goto out;
    }
    puts("VIRT CONNECTIVITY maps=44");
    stage = "PROG_LOAD";
    unsigned rejected = 0;
    for (size_t i = 0; i < N(programs); ++i) {
        const struct program *p = programs + i;
        name = p->name;
        progs[i] = load_program(p, types[p->image]);
        if (progs[i] < 0) {
            printf("VIRT CONNECTIVITY rejected %s errno=%d detail=%s\n", name, errno, category());
            ++rejected;
            continue;
        }
        struct bpf_prog_info pi = {};
        char expected_name[BPF_OBJ_NAME_LEN] = {};
        if (p->image == 1)
            strlcpy(expected_name, p->symbol, sizeof(expected_name));
        if (info(progs[i], &pi, sizeof(pi)) || !pi.id || pi.type != p->type ||
            memcmp(pi.name, expected_name, sizeof(expected_name)) ||
            !pi.jited_prog_len || !pi.xlated_prog_len ||
            (p->func_tid && (!pi.btf_id || pi.nr_func_info != 1 || !pi.nr_line_info))) {
            printf("VIRT CONNECTIVITY info failure %s errno=%d\n", name, errno);
            ++rejected;
            continue;
        }
        ids[i] = pi.id;
    }
    if (rejected) {
        errno = EINVAL;
        name = "programs";
        goto out;
    }
    puts("VIRT CONNECTIVITY JIT=27");
    stage = "cgroup";
    if (mkdir(TEST_GROUP, 0755) < 0)
        goto out;
    created = 1;
    cg = open(TEST_GROUP, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (cg < 0)
        goto out;
    for (size_t i = 0; i < N(programs); ++i) {
        int hook = attach_type(programs + i);
        if (hook < 0)
            continue;
        name = programs[i].name;
        stage = "empty";
        if (query_matches(cg, hook, 0))
            goto out;
        union bpf_attr attr = {};
        attr.target_fd = cg;
        attr.attach_type = hook;
        attr.attach_bpf_fd = progs[i];
        stage = "attach";
        if (bpf(BPF_PROG_ATTACH, &attr))
            goto out;
        attached[i] = 1;
        ++active;
        stage = "query";
        if (query_matches(cg, hook, ids[i]))
            goto out;
    }
    puts("VIRT CONNECTIVITY queried all attached IDs");
    stage = "traffic";
    name = "guest";
    if (active != 14 || test_traffic(TEST_GROUP, netd_map_fd))
        goto out;
    result = 0;

out:
    if (result)
        printf("VIRT FAIL connectivity stage=%s name=%s errno=%d detail=%s\n",
               stage, name, errno, !strcmp(stage, "BTF_LOAD") ? category() : "-");
    for (size_t i = N(programs); i-- > 0;) {
        if (!attached[i])
            continue;
        union bpf_attr attr = {};
        attr.target_fd = cg;
        attr.attach_bpf_fd = progs[i];
        attr.attach_type = attach_type(programs + i);
        if (bpf(BPF_PROG_DETACH, &attr) || query_matches(cg, attr.attach_type, 0)) {
            printf("VIRT FAIL connectivity detach %s errno=%d\n", programs[i].name, errno);
            result = 1;
        }
    }
    if (cg >= 0)
        close(cg);
    if (created && rmdir(TEST_GROUP))
        result = 1;
    for (size_t i = 0; i < N(progs); ++i)
        if (progs[i] >= 0)
            close(progs[i]);
    for (size_t i = 0; i < N(map_fds); ++i)
        if (map_fds[i] >= 0)
            close(map_fds[i]);
    for (size_t i = 0; i < N(types); ++i)
        if (types[i] >= 0)
            close(types[i]);
    if (!result)
        printf("VIRT CONNECTIVITY attached=%u detached=%u\n", active, active);
    return result;
}
