// SPDX-License-Identifier: GPL-2.0-only
/* ARM64 virt init. Exercise fresh BTF objects and a private, unbound socket. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/bpf.h>
#include <linux/btf.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Type 1 is a 32-bit integer. Type 2 is a pair of type 1 members. */
struct types {
    struct btf_type word;
    uint32_t bits;
    struct btf_type pair;
    struct btf_member fields[2];
};

struct fixture {
    struct btf_header header;
    struct types types;
    char names[20];
};

static const struct fixture object = {
    .header = {
        .magic = BTF_MAGIC, .version = BTF_VERSION,
        .hdr_len = sizeof(struct btf_header),
        .type_len = sizeof(struct types),
        .str_off = sizeof(struct types),
        .str_len = sizeof(object.names)
    },
    .types = {
        .word = { .name_off = 1, .info = BTF_KIND_INT << 24, .size = 4 },
        .bits = 32,
        .pair = { .name_off = 5, .info = (BTF_KIND_STRUCT << 24) | 2, .size = 8 },
        .fields = {
            { .name_off = 11, .type = 1, .offset = 0 },
            { .name_off = 14, .type = 1, .offset = 32 }
        }
    },
    .names = "\0u32\0stats\0lo\0hi"
};

_Static_assert(sizeof(object) == 96, "BTF object layout");
_Static_assert(offsetof(union bpf_attr, btf_value_type_id) == 56, "map ABI");
_Static_assert(BPF_BTF_LOAD == 18 && BPF_BTF_GET_FD_BY_ID == 19, "BTF ABI");

static int read_info(int fd, void *out, uint32_t len)
{
    union bpf_attr attr = {};
    attr.info.bpf_fd = fd;
    attr.info.info_len = len;
    attr.info.info = (uintptr_t)out;
    return (int)syscall(__NR_bpf, BPF_OBJ_GET_INFO_BY_FD, &attr, 16);
}

static int create_typed(int fd, unsigned int kind)
{
    union bpf_attr attr = {};
    attr.map_type = kind;
    attr.key_size = 4;
    attr.value_size = 8;
    attr.btf_fd = fd;
    attr.btf_key_type_id = 1;
    attr.btf_value_type_id = 2;
    if (kind == BPF_MAP_TYPE_SK_STORAGE)
        attr.map_flags = BPF_F_NO_PREALLOC;
    else
        attr.max_entries = 1;
    return (int)syscall(__NR_bpf, BPF_MAP_CREATE, &attr, 60);
}

static int exchange(int fd, uint32_t key)
{
    uint32_t sent[2] = {42, 84}, got[2] = {};
    union bpf_attr attr = {};
    attr.map_fd = fd;
    attr.key = (uintptr_t)&key;
    attr.value = (uintptr_t)sent;
    if (syscall(__NR_bpf, BPF_MAP_UPDATE_ELEM, &attr, 32))
        return -1;
    attr.value = (uintptr_t)got;
    if (syscall(__NR_bpf, BPF_MAP_LOOKUP_ELEM, &attr, 32))
        return -1;
    if (memcmp(sent, got, sizeof(sent))) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int btftest(void)
{
    union bpf_attr attr = {};
    struct fixture copy = {};
    struct bpf_btf_info info = {};
    struct bpf_map_info map = {};
    int btf = -1, array = -1, storage = -1, sock = -1;
    const char *step = "require_init";
    int rc = -1;

    if (getpid() != 1)
        return -1;
    step = "load";
    attr.btf = (uintptr_t)&object;
    attr.btf_size = sizeof(object);
    btf = syscall(__NR_bpf, BPF_BTF_LOAD, &attr, 28);
    if (btf < 0)
        goto out;

    step = "info";
    info.btf = (uintptr_t)&copy;
    info.btf_size = sizeof(copy);
    if (read_info(btf, &info, sizeof(info)) || !info.id ||
        info.btf_size != sizeof(copy) || memcmp(&object, &copy, sizeof(copy)))
        goto out;
    step = "typed_array";
    array = create_typed(btf, BPF_MAP_TYPE_ARRAY);
    if (array < 0 || exchange(array, 0))
        goto out;
    step = "array_metadata";
    if (read_info(array, &map, sizeof(map)) || map.btf_id != info.id ||
        map.btf_key_type_id != 1 || map.btf_value_type_id != 2)
        goto out;

    /* Exercise only a BTF ID whose lifetime is now held by our map. */
    close(btf);
    memset(&attr, 0, sizeof(attr));
    attr.btf_id = info.id;
    step = "reopen_by_id";
    btf = syscall(__NR_bpf, BPF_BTF_GET_FD_BY_ID, &attr, sizeof(attr.btf_id));
    if (btf < 0)
        goto out;
    step = "typed_storage";
    storage = create_typed(btf, BPF_MAP_TYPE_SK_STORAGE);
    if (storage < 0)
        goto out;
    memset(&map, 0, sizeof(map));
    if (read_info(storage, &map, sizeof(map)) || map.btf_id != info.id ||
        map.btf_key_type_id != 1 || map.btf_value_type_id != 2)
        goto out;
    step = "socket_value";
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0 || exchange(storage, (uint32_t)sock))
        goto out;
    puts("VIRT BTF type round-trip, array metadata and socket storage OK");
    rc = 0;
out:
    if (rc)
        printf("VIRT FAIL btf step=%s errno=%d\n", step, errno);
    if (sock >= 0)
        close(sock);
    if (storage >= 0)
        close(storage);
    if (array >= 0)
        close(array);
    if (btf >= 0)
        close(btf);
    return rc;
}
