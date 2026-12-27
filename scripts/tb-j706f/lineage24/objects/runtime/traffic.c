// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 virt guest. The loader supplies its own fresh netd maps. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/bpf.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define NETD_GROUP "/sys/fs/cgroup/test-peer/j706f"
#define APP_UID 10123u
#define TEST_PORT 44001
#define OEM_DENY_1 (1u << 9)

enum scenario { ALLOWED, BLOCK_BIND, BLOCK_CREATE, RESTORED, SOCKOPT };

/* Keep in sync with API 37 internal_net_api.h and BpfHandler::getsockoptTest. */
static int drop_reason(void)
{
    const int option = 0xAD01D01;
    int sock = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return 12;
    uint64_t word = UINT64_MAX;
    socklen_t len = sizeof(word);
    if (getsockopt(sock, SOL_SOCKET, option, &word, &len) ||
        len != sizeof(word) || word != 0)
        return 13;
    len = sizeof(word) - 1;
    if (getsockopt(sock, SOL_SOCKET, option, &word, &len) != -1 || errno != EPERM)
        return 14;
    int reuse = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)))
        return 15;
    reuse = 0;
    len = sizeof(reuse);
    if (getsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, &len) ||
        len != sizeof(reuse) || !reuse)
        return 16;
    return close(sock) ? 17 : 0;
}

/* Verify the FD contract before passing stack buffers to map operations. */
static int layout(int fd, uint32_t type, uint32_t bytes)
{
    struct bpf_map_info info = {};
    union bpf_attr a = {};
    if (fd < 0)
        return 0;
    a.info.bpf_fd = fd;
    a.info.info_len = sizeof(info);
    a.info.info = (uintptr_t)&info;
    return !syscall(__NR_bpf, BPF_OBJ_GET_INFO_BY_FD, &a, sizeof(a)) &&
           info.type == type && info.key_size == sizeof(uint32_t) && info.value_size == bytes;
}

static int map_op(int fd, enum bpf_cmd op, uint32_t key, void *value)
{
    union bpf_attr a = {};
    a.map_fd = fd;
    a.key = (uintptr_t)&key;
    a.value = (uintptr_t)value;
    return (int)syscall(__NR_bpf, op, &a, sizeof(a));
}

static int absent(int fd, uint32_t key)
{
    uint64_t scratch[4];
    return map_op(fd, BPF_MAP_LOOKUP_ELEM, key, scratch) == -1 && errno == ENOENT;
}

/* The child joins the test cgroup before opening any socket. Only PID 1
 * controls the policy. The application has no need for inherited map FDs.
 */
static int exercise(enum scenario which)
{
    int group = open(NETD_GROUP "/cgroup.procs", O_WRONLY | O_CLOEXEC);
    if (group < 0 || write(group, "0\n", 2) != 2)
        return 1;
    close(group);
    for (int i = 3; i < 1024; ++i)
        close(i);
    if (setgroups(0, NULL) || setgid(APP_UID) || setuid(APP_UID) || geteuid() != APP_UID)
        return 2;

    if (which == SOCKOPT)
        return drop_reason();
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (which == BLOCK_CREATE)
        return sock == -1 && (errno == EPERM || errno == EACCES) ? 0 : 3;
    if (sock < 0)
        return 4;
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(TEST_PORT),
    };
    int ret = bind(sock, (struct sockaddr *)&addr, sizeof(addr));
    if (which == BLOCK_BIND)
        return ret == -1 && (errno == EPERM || errno == EACCES) ? 0 : 5;
    if (ret)
        return 6;
    if (which == RESTORED)
        return 0;

    /* A connected loopback receiver lets ingress see the same owner. */
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)))
        return 7;
    const char frame[] = "test-udp";
    char received[sizeof(frame) + 1];
    if (send(sock, frame, sizeof(frame), 0) != (ssize_t)sizeof(frame))
        return 8;
    struct pollfd ready = { .fd = sock, .events = POLLIN };
    if (poll(&ready, 1, 3000) != 1 || !(ready.revents & POLLIN))
        return 9;
    if (recv(sock, received, sizeof(received), 0) != (ssize_t)sizeof(frame) ||
        memcmp(frame, received, sizeof(frame)))
        return 10;
    return close(sock) ? 11 : 0;
}

static int run_case(const char *name, enum scenario which)
{
    pid_t child = fork();
    if (child < 0)
        return 1;
    if (!child) {
        alarm(6);
        _exit(exercise(which));
    }
    int status;
    for (unsigned i = 0; i < 1000; ++i) {
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            printf("VIRT %s netd_%s stage=%d\n", code ? "FAIL" : "PASS", name, code);
            return !!code;
        }
        if (r < 0 && errno != EINTR)
            return 1;
        usleep(10000);
    }
    kill(child, SIGKILL);
    for (unsigned i = 0; i < 100 && waitpid(child, &status, WNOHANG) == 0; ++i)
        usleep(10000);
    puts("VIRT FAIL netd_traffic_timeout");
    return 1;
}

/* The two records must describe the synthetic datagram sent by our child.
 * No host packets, real UIDs or raw records are logged or retained.
 */
static int traced_udp(int enabled, int ring)
{
    const size_t page = 4096, size = 32 * 1024;
    uint8_t on = 1, off = 0;
    struct bpf_map_info info = {};
    union bpf_attr attr = {};
    attr.info.bpf_fd = ring;
    attr.info.info_len = sizeof(info);
    attr.info.info = (uintptr_t)&info;
    if (!layout(enabled, BPF_MAP_TYPE_ARRAY, sizeof(on)) ||
        syscall(__NR_bpf, BPF_OBJ_GET_INFO_BY_FD, &attr, sizeof(attr)) ||
        info.type != BPF_MAP_TYPE_RINGBUF || info.max_entries != size)
        return 1;
    uint64_t *consumer = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
    if (consumer == MAP_FAILED)
        return 1;
    uint64_t *producer = mmap(NULL, page + 2 * size, PROT_READ, MAP_SHARED, ring, (off_t)page);
    int result = 1;
    if (producer == MAP_FAILED || __atomic_load_n(consumer, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(producer, __ATOMIC_ACQUIRE) ||
        map_op(enabled, BPF_MAP_UPDATE_ELEM, 0, &on))
        goto out;
    int failed = run_case("udp", ALLOWED);
    if (map_op(enabled, BPF_MAP_UPDATE_ELEM, 0, &off) || failed)
        goto out;
    /* PacketTrace is fixed at 32 bytes with an 8-byte ring header. */
    uint64_t end = __atomic_load_n(producer, __ATOMIC_ACQUIRE);
    if (!end || end > size || end % 40)
        goto out;
    unsigned directions = 0;
    for (uint64_t pos = 0; pos < end; pos += 40) {
        const unsigned char *record = (const unsigned char *)producer + page + pos;
        uint32_t length = __atomic_load_n((const uint32_t *)record, __ATOMIC_ACQUIRE);
        if (length != 32)
            goto out;
        const unsigned char *data = record + 8;
        uint32_t uid;
        uint16_t src, dst;
        memcpy(&uid, data + 16, sizeof(uid));
        memcpy(&src, data + 24, sizeof(src));
        memcpy(&dst, data + 26, sizeof(dst));
        if (uid == APP_UID && src == htons(TEST_PORT) && dst == htons(TEST_PORT) &&
            data[29] == IPPROTO_UDP && data[31] == 4)
            directions |= 1U << (data[28] & 1U);
    }
    __atomic_store_n(consumer, end, __ATOMIC_RELEASE);
    if (directions == 3) {
        puts("VIRT PASS netd_packet_trace");
        result = 0;
    }
out:
    if (producer != MAP_FAILED)
        munmap(producer, page + 2 * size);
    munmap(consumer, page);
    return result;
}

int test_traffic(const char *subgroup, int (*map_fd)(const char *))
{
    if (getpid() != 1 || !map_fd || !subgroup || strcmp(subgroup, NETD_GROUP))
        return 1;
    char board[64] = {};
    int dt = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);
    if (dt < 0)
        return 1;
    ssize_t n = read(dt, board, sizeof(board) - 1);
    close(dt);
    if (n <= 0 || strcmp(board, "linux,dummy-virt"))
        return 1;

    const int blocked = map_fd("blocked_ports_map"), perms = map_fd("uid_permission_map");
    const int stats = map_fd("app_uid_stats_map"), config = map_fd("configuration_map");
    const int owner = map_fd("uid_owner_map");
    /* netd indexes the bitmap by the raw network-order port. */
    uint32_t port = htons(TEST_PORT), key = port >> 6;
    uint64_t word = 0, mask = UINT64_C(1) << (port & 63);
    uint32_t base = 0, deny = OEM_DENY_1;
    struct { uint32_t iif, rule; } user = {0, OEM_DENY_1};
    uint8_t no_internet = 0;
    struct { uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes; } count = {};
    if (!layout(blocked, BPF_MAP_TYPE_ARRAY, sizeof(word)) ||
        !layout(config, BPF_MAP_TYPE_ARRAY, sizeof(base)) ||
        !layout(perms, BPF_MAP_TYPE_HASH, sizeof(no_internet)) ||
        !layout(owner, BPF_MAP_TYPE_HASH, sizeof(user)) ||
        !layout(stats, BPF_MAP_TYPE_HASH, sizeof(count))) {
        puts("VIRT FAIL netd_map_contract");
        return 1;
    }
    if (map_op(blocked, BPF_MAP_LOOKUP_ELEM, key, &word) || word ||
        map_op(config, BPF_MAP_LOOKUP_ELEM, 0, &base) || base ||
        !absent(perms, APP_UID) || !absent(owner, APP_UID) || !absent(stats, APP_UID))
        return 1;

    struct ifreq req = { .ifr_name = "lo" };
    int ctl = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (ctl < 0)
        return 1;
    int result = 1, up = 0, changed_port = 0, changed_perm = 0;
    int changed_config = 0, changed_owner = 0;
    if (ioctl(ctl, SIOCGIFFLAGS, &req) || !(req.ifr_flags & IFF_LOOPBACK))
        goto out;
    if (!(req.ifr_flags & IFF_UP)) {
        req.ifr_flags |= IFF_UP;
        if (ioctl(ctl, SIOCSIFFLAGS, &req))
            goto out;
        up = 1;
    }
    if (traced_udp(map_fd("packet_trace_enabled_map"), map_fd("packet_trace_ringbuf"))) {
        puts("VIRT FAIL netd_packet_trace");
        goto out;
    }
    if (map_op(stats, BPF_MAP_LOOKUP_ELEM, APP_UID, &count) ||
        !count.rx_packets || !count.tx_packets || !count.rx_bytes || !count.tx_bytes) {
        puts("VIRT FAIL netd_uid_stats");
        goto out;
    }
    puts("VIRT PASS netd_uid_stats");
    if (map_op(blocked, BPF_MAP_UPDATE_ELEM, key, &mask))
        goto out;
    changed_port = 1;
    if (run_case("blocked_bind", BLOCK_BIND) || map_op(blocked, BPF_MAP_UPDATE_ELEM, key, &word))
        goto out;
    changed_port = 0;
    if (map_op(perms, BPF_MAP_UPDATE_ELEM, APP_UID, &no_internet))
        goto out;
    changed_perm = 1;
    if (run_case("permission_denied", BLOCK_CREATE) ||
        map_op(perms, BPF_MAP_DELETE_ELEM, APP_UID, NULL))
        goto out;
    changed_perm = 0;
    if (map_op(owner, BPF_MAP_UPDATE_ELEM, APP_UID, &user))
        goto out;
    changed_owner = 1;
    if (map_op(config, BPF_MAP_UPDATE_ELEM, 0, &deny))
        goto out;
    changed_config = 1;
    if (run_case("owner_denied", BLOCK_CREATE) || map_op(config, BPF_MAP_UPDATE_ELEM, 0, &base))
        goto out;
    changed_config = 0;
    if (map_op(owner, BPF_MAP_DELETE_ELEM, APP_UID, NULL))
        goto out;
    changed_owner = 0;
    if (run_case("restored", RESTORED))
        goto out;
    result = run_case("drop_reason", SOCKOPT);
out:
    if (changed_port)
        map_op(blocked, BPF_MAP_UPDATE_ELEM, key, &word);
    if (changed_perm)
        map_op(perms, BPF_MAP_DELETE_ELEM, APP_UID, NULL);
    if (changed_config)
        map_op(config, BPF_MAP_UPDATE_ELEM, 0, &base);
    if (changed_owner)
        map_op(owner, BPF_MAP_DELETE_ELEM, APP_UID, NULL);
    if (map_op(stats, BPF_MAP_DELETE_ELEM, APP_UID, NULL) && errno != ENOENT)
        result = 1;
    if (up) {
        req.ifr_flags &= ~IFF_UP;
        if (ioctl(ctl, SIOCSIFFLAGS, &req))
            result = 1;
    }
    close(ctl);
    return result;
}
