// SPDX-License-Identifier: GPL-2.0-only
/* Disposable QEMU virt PID 1 fixture. All endpoints are local to lo. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_CG "/sys/fs/cgroup/test-peer/socket-selftest"
_Static_assert(BPF_PROG_QUERY == 16 && BPF_PROG_TYPE_CGROUP_SOCK_ADDR == 18,
               "unexpected BPF commands");
_Static_assert(offsetof(union bpf_attr, expected_attach_type) == 68 &&
               offsetof(union bpf_attr, query.prog_cnt) == 24, "BPF ABI");

typedef union {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} address;

/* The 4.14 backport preserves the 5.10 attach IDs. */
enum test_op { NEW_SOCKET, RELEASE, POST_BIND, UDP_SEND, UDP_RECV,
               LOCAL_NAME, PEER_NAME, GET_OPTION, SET_OPTION, SET_IP_TOS };

struct route {
    enum test_op op;
    const char *name;
    unsigned kind;
    unsigned hook4;
    unsigned hook6;
    int may_deny;
};

static const struct route routes[] = {
    { NEW_SOCKET, "create", BPF_PROG_TYPE_CGROUP_SOCK,
      BPF_CGROUP_INET_SOCK_CREATE, BPF_CGROUP_INET_SOCK_CREATE, 1 },
    { RELEASE, "release", BPF_PROG_TYPE_CGROUP_SOCK,
      BPF_CGROUP_INET_SOCK_RELEASE, BPF_CGROUP_INET_SOCK_RELEASE, 0 },
    { POST_BIND, "postbind", BPF_PROG_TYPE_CGROUP_SOCK,
      BPF_CGROUP_INET4_POST_BIND, BPF_CGROUP_INET6_POST_BIND, 1 },
    { UDP_SEND, "udp_send", BPF_PROG_TYPE_CGROUP_SOCK_ADDR,
      BPF_CGROUP_UDP4_SENDMSG, BPF_CGROUP_UDP6_SENDMSG, 1 },
    { UDP_RECV, "udp_recv", BPF_PROG_TYPE_CGROUP_SOCK_ADDR,
      BPF_CGROUP_UDP4_RECVMSG, BPF_CGROUP_UDP6_RECVMSG, 0 },
    { LOCAL_NAME, "getsockname", BPF_PROG_TYPE_CGROUP_SOCK_ADDR,
      BPF_CGROUP_INET4_GETSOCKNAME, BPF_CGROUP_INET6_GETSOCKNAME, 0 },
    { PEER_NAME, "getpeername", BPF_PROG_TYPE_CGROUP_SOCK_ADDR,
      BPF_CGROUP_INET4_GETPEERNAME, BPF_CGROUP_INET6_GETPEERNAME, 0 },
    { GET_OPTION, "getsockopt", BPF_PROG_TYPE_CGROUP_SOCKOPT,
      BPF_CGROUP_GETSOCKOPT, BPF_CGROUP_GETSOCKOPT, 1 },
    { SET_OPTION, "setsockopt", BPF_PROG_TYPE_CGROUP_SOCKOPT,
      BPF_CGROUP_SETSOCKOPT, BPF_CGROUP_SETSOCKOPT, 1 },
};

static int new_map(void)
{
    union bpf_attr a = {0};
    a.map_type = BPF_MAP_TYPE_ARRAY;
    a.key_size = sizeof(uint32_t);
    a.value_size = sizeof(uint32_t);
    a.max_entries = 1;
    return (int)syscall(__NR_bpf, BPF_MAP_CREATE, &a, sizeof(a));
}

static int marked(int map, int expected)
{
    uint32_t key = 0, val = 0;
    union bpf_attr a = {0};
    a.map_fd = map;
    a.key = (uintptr_t)&key;
    a.value = (uintptr_t)&val;
    if (syscall(__NR_bpf, BPF_MAP_LOOKUP_ELEM, &a, sizeof(a)))
        return -1;
    if (val == (uint32_t)expected)
        return 0;
    errno = EPROTO;
    return -1;
}

/* A marker in an owned array proves execution, even for hooks that only
 * observe calls and must always return one.
 */
static int load_rule(unsigned type, unsigned hook, int map, int reject)
{
    const struct bpf_insn rule[] = {
        { .code = BPF_ST | BPF_MEM | BPF_W, .dst_reg = BPF_REG_10, .off = -4, .imm = 0 },
        { .code = BPF_ST | BPF_MEM | BPF_W, .dst_reg = BPF_REG_10, .off = -8, .imm = 1 },
        { .code = BPF_LD | BPF_DW | BPF_IMM, .dst_reg = BPF_REG_1,
          .src_reg = BPF_PSEUDO_MAP_FD, .imm = map },
        {0},
        { .code = BPF_ALU64 | BPF_MOV | BPF_X, .dst_reg = BPF_REG_2, .src_reg = BPF_REG_10 },
        { .code = BPF_ALU64 | BPF_ADD | BPF_K, .dst_reg = BPF_REG_2, .imm = -4 },
        { .code = BPF_ALU64 | BPF_MOV | BPF_X, .dst_reg = BPF_REG_3, .src_reg = BPF_REG_10 },
        { .code = BPF_ALU64 | BPF_ADD | BPF_K, .dst_reg = BPF_REG_3, .imm = -8 },
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_4, .imm = BPF_ANY },
        { .code = BPF_JMP | BPF_CALL, .imm = BPF_FUNC_map_update_elem },
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = !reject },
        { .code = BPF_JMP | BPF_EXIT },
    };
    union bpf_attr a = {0};
    a.prog_type = type;
    a.insns = (uintptr_t)rule;
    a.insn_cnt = sizeof(rule) / sizeof(rule[0]);
    a.license = (uintptr_t)"GPL";
    a.expected_attach_type = hook;
    return (int)syscall(__NR_bpf, BPF_PROG_LOAD, &a, 72);
}

static int change_rule(int cg, int prog, unsigned hook, int cmd)
{
    union bpf_attr a = {0};
    a.target_fd = cg;
    a.attach_bpf_fd = prog;
    a.attach_type = hook;
    return (int)syscall(__NR_bpf, cmd, &a, 16);
}

static int check_count(int cg, unsigned hook, unsigned expected)
{
    uint32_t direct = 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = 0;
        union bpf_attr a = {0};
        a.query.target_fd = cg;
        a.query.attach_type = hook;
        a.query.query_flags = i ? BPF_F_QUERY_EFFECTIVE : 0;
        a.query.prog_cnt = 1;
        a.query.prog_ids = (uintptr_t)&id;
        if (syscall(__NR_bpf, BPF_PROG_QUERY, &a, 32))
            return -1;
        if (a.query.prog_cnt != expected || a.query.attach_flags ||
            !!id != !!expected || (i && id != direct)) {
            errno = EPROTO;
            return -1;
        }
        direct = id;
    }
    return 0;
}

static int trial(int cg, int af, const struct route *test, int reject)
{
    address dst = {0}, from = {0};
    socklen_t len = af == AF_INET ? sizeof(dst.v4) : sizeof(dst.v6);
    socklen_t n = len;
    unsigned hook = af == AF_INET ? test->hook4 : test->hook6;
    int opt = 1, fd = -1, rx = -1, map = -1, prog = -1, attached = 0;
    int ret = -1, err = 0;
    char byte = 0;
    const char *step = "prepare";

    dst.sa.sa_family = af;
    if (af == AF_INET)
        dst.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else
        dst.v6.sin6_addr = in6addr_loopback;
    if (test->op != NEW_SOCKET) {
        fd = socket(af, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0)
            goto failed;
    }
    if (test->op == UDP_RECV || test->op == UDP_SEND || test->op == PEER_NAME) {
        rx = socket(af, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (rx < 0 || bind(rx, &dst.sa, len) || getsockname(rx, &dst.sa, &n))
            goto failed;
        if (test->op == PEER_NAME && connect(fd, &dst.sa, len))
            goto failed;
        if (test->op == UDP_RECV) {
            struct pollfd p = { .fd = rx, .events = POLLIN };
            if (sendto(fd, "v", 1, 0, &dst.sa, len) != 1 || poll(&p, 1, 2000) != 1)
                goto failed;
        }
    }
    step = "map";
    map = new_map();
    if (map < 0 || marked(map, 0))
        goto failed;
    step = "load";
    prog = load_rule(test->kind, hook, map, reject);
    if (prog < 0)
        goto failed;
    step = "attach";
    if (check_count(cg, hook, 0) || change_rule(cg, prog, hook, BPF_PROG_ATTACH))
        goto failed;
    attached = 1;
    step = "query";
    if (check_count(cg, hook, 1))
        goto failed;
    step = "exercise";
    switch (test->op) {
    case NEW_SOCKET:
        fd = socket(af, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        ret = fd < 0 ? -1 : 0;
        break;
    case RELEASE:
        ret = close(fd);
        fd = -1;
        break;
    case POST_BIND:
        ret = bind(fd, &dst.sa, len);
        break;
    case UDP_SEND:
        ret = sendto(fd, "v", 1, 0, &dst.sa, len) == 1 ? 0 : -1;
        break;
    case UDP_RECV:
        ret = recvfrom(rx, &byte, 1, 0, &from.sa, &n) == 1 &&
              byte == 'v' && from.sa.sa_family == af ? 0 : -1;
        break;
    case LOCAL_NAME:
        ret = getsockname(fd, &from.sa, &n);
        break;
    case PEER_NAME:
        ret = getpeername(fd, &from.sa, &n);
        break;
    case GET_OPTION:
        n = sizeof(opt);
        ret = getsockopt(fd, SOL_SOCKET, SO_TYPE, &opt, &n);
        if (!ret && opt != SOCK_DGRAM) {
            errno = EPROTO;
            goto failed;
        }
        break;
    case SET_OPTION:
        ret = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        break;
    case SET_IP_TOS:
        opt = 0x10;
        if (setsockopt(fd, IPPROTO_IP, IP_TOS, &opt, sizeof(opt)))
            goto failed;
        step = "readback";
        opt = 0;
        n = sizeof(opt);
        ret = getsockopt(fd, IPPROTO_IP, IP_TOS, &opt, &n);
        if (!ret && (n != sizeof(opt) || opt != 0x10)) {
            errno = EPROTO;
            goto failed;
        }
        break;
    }
    if (reject ? ret != -1 || errno != EPERM : ret != 0)
        goto failed;
    step = "marker";
    if (marked(map, 1))
        goto failed;
    step = "detach";
    if (change_rule(cg, prog, hook, BPF_PROG_DETACH))
        goto failed;
    attached = 0;
    if (check_count(cg, hook, 0))
        goto failed;
    if (reject && test->op == POST_BIND) {
        step = "retry";
        if (bind(fd, &dst.sa, len))
            goto failed;
    }
    goto finish;
failed:
    err = errno ? errno : EPROTO;
finish:
    if (attached)
        change_rule(cg, prog, hook, BPF_PROG_DETACH);
    if (prog >= 0)
        close(prog);
    if (map >= 0)
        close(map);
    if (fd >= 0)
        close(fd);
    if (rx >= 0)
        close(rx);
    printf("VIRT %s socket_%s%d_%s step=%s errno=%d\n", err ? "FAIL" : "PASS",
           test->name, af == AF_INET ? 4 : 6, reject ? "reject" : "allow", step, err);
    return !!err;
}

static int child_tests(void)
{
    int fd = open(TEST_CG "/cgroup.procs", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return 1;
    int moved = write(fd, "0\n", 2) == 2;
    close(fd);
    if (!moved)
        return 1;
    int cg = open(TEST_CG, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (cg < 0)
        return 1;
    /* An allow-only hook must leave protocol options with the user buffer. */
    const struct route tos = { SET_IP_TOS, "ip_tos", BPF_PROG_TYPE_CGROUP_SOCKOPT,
                               BPF_CGROUP_SETSOCKOPT, 0, 0 };
    int failed = trial(cg, AF_INET, &tos, 0);
    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i)
        for (int v6 = 0; v6 <= 1; ++v6)
            for (int reject = 0; reject <= routes[i].may_deny; ++reject)
                failed |= trial(cg, v6 ? AF_INET6 : AF_INET, &routes[i], reject);
    close(cg);
    return failed;
}

int socktest(void)
{
    if (getpid() != 1)
        return 1;
    int dt = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);
    char board[64] = {0};
    if (dt < 0)
        return 1;
    ssize_t n = read(dt, board, sizeof(board) - 1);
    close(dt);
    if (n <= 0 || strcmp(board, "linux,dummy-virt") || mkdir(TEST_CG, 0755))
        return 1;
    int result = 1, restore = 0;
    struct ifreq req = { .ifr_name = "lo" };
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || ioctl(fd, SIOCGIFFLAGS, &req) || !(req.ifr_flags & IFF_LOOPBACK))
        goto out;
    if (!(req.ifr_flags & IFF_UP)) {
        req.ifr_flags |= IFF_UP;
        if (ioctl(fd, SIOCSIFFLAGS, &req))
            goto out;
        restore = 1;
    }
    pid_t pid = fork();
    if (!pid) {
        int status = child_tests();
        fflush(stdout);
        _exit(status);
    }
    if (pid > 0) {
        int st;
        for (unsigned i = 0; i < 3000; ++i) {
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid) {
                result = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
                goto out;
            }
            if (r < 0 && errno != EINTR)
                goto out;
            usleep(10000);
        }
        kill(pid, SIGKILL);
        for (unsigned i = 0; i < 100 && waitpid(pid, &st, WNOHANG) == 0; ++i)
            usleep(10000);
        puts("VIRT FAIL socket_timeout");
    }
out:
    if (restore) {
        req.ifr_flags &= ~IFF_UP;
        if (ioctl(fd, SIOCSIFFLAGS, &req))
            result = 1;
    }
    if (fd >= 0)
        close(fd);
    if (rmdir(TEST_CG))
        result = 1;
    return result;
}
