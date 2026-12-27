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

#define TEST_CG "/sys/fs/cgroup/test-peer/lo-selftest"
_Static_assert(BPF_PROG_QUERY == 16 && BPF_PROG_TYPE_CGROUP_SOCK_ADDR == 18,
               "unexpected BPF commands");
_Static_assert(offsetof(union bpf_attr, expected_attach_type) == 68 &&
               offsetof(union bpf_attr, query.prog_cnt) == 24, "BPF ABI");

typedef union {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} address;

static int load_rule(unsigned hook, uint16_t port_be)
{
    /* Bind or connect to this one port is denied. Everything else passes. */
    const struct bpf_insn rule[] = {
        { .code = BPF_LDX | BPF_MEM | BPF_W, .dst_reg = BPF_REG_2,
          .src_reg = BPF_REG_1, .off = offsetof(struct bpf_sock_addr, user_port) },
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0 },
        { .code = BPF_JMP | BPF_JEQ | BPF_K, .dst_reg = BPF_REG_2,
          .imm = port_be, .off = 1 },
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 1 },
        { .code = BPF_JMP | BPF_EXIT },
    };
    union bpf_attr a = {0};
    a.prog_type = BPF_PROG_TYPE_CGROUP_SOCK_ADDR;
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

/* Obtain a fresh, assigned loopback port. Retain the socket for connect. */
static int endpoint(int af, int type, address *addr, socklen_t len, int serve)
{
    addr->sa.sa_family = af;
    if (af == AF_INET)
        addr->v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else
        addr->v6.sin6_addr = in6addr_loopback;
    int fd = socket(af, type | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (bind(fd, &addr->sa, len) || getsockname(fd, &addr->sa, &len) ||
        (serve && type == SOCK_STREAM && listen(fd, 2))) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static int try_op(int af, int type, int connecting, const address *addr,
                  socklen_t len, int deny)
{
    int fd = socket(af, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    int ret = connecting ? connect(fd, &addr->sa, len) : bind(fd, &addr->sa, len);
    int error = ret ? errno : 0;
    if (!deny && connecting && error == EINPROGRESS) {
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        socklen_t size = sizeof(error);
        int n = poll(&p, 1, 2000);
        if (n <= 0)
            error = n ? errno : ETIMEDOUT;
        else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size))
            error = errno;
    }
    close(fd);
    if (error == (deny ? EPERM : 0))
        return 0;
    errno = error ? error : EPROTO;
    return -1;
}

static int test_case(int cg, int af, int type, int connecting)
{
    const int ipv4 = af == AF_INET;
    const unsigned hook = connecting ?
        (ipv4 ? BPF_CGROUP_INET4_CONNECT : BPF_CGROUP_INET6_CONNECT) :
        (ipv4 ? BPF_CGROUP_INET4_BIND : BPF_CGROUP_INET6_BIND);
    const socklen_t len = ipv4 ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    address target = {0}, allowed = {0};
    int service = -1, control = -1, prog = -1, attached = 0, err = 0;
    const char *step = "query_before";
    if (check_count(cg, hook, 0))
        goto failed;
    step = "loopback";
    service = endpoint(af, type, &target, len, connecting);
    if (service < 0)
        goto failed;
    if (connecting) {
        control = endpoint(af, type, &allowed, len, 1);
        if (control < 0)
            goto failed;
    } else {
        close(service);
        service = -1;
        allowed = target;
        if (ipv4)
            allowed.v4.sin_port = 0;
        else
            allowed.v6.sin6_port = 0;
    }
    step = "load";
    prog = load_rule(hook, ipv4 ? target.v4.sin_port : target.v6.sin6_port);
    if (prog < 0)
        goto failed;
    step = "attach";
    if (change_rule(cg, prog, hook, BPF_PROG_ATTACH))
        goto failed;
    attached = 1;
    step = "query_live";
    if (check_count(cg, hook, 1))
        goto failed;
    step = "deny";
    if (try_op(af, type, connecting, &target, len, 1))
        goto failed;
    step = "allow";
    if (try_op(af, type, connecting, &allowed, len, 0))
        goto failed;
    step = "detach";
    if (change_rule(cg, prog, hook, BPF_PROG_DETACH))
        goto failed;
    attached = 0;
    step = "query_after";
    if (check_count(cg, hook, 0))
        goto failed;
    step = "restored";
    if (try_op(af, type, connecting, &target, len, 0))
        goto failed;
    goto finish;
failed:
    err = errno;
finish:
    if (attached && change_rule(cg, prog, hook, BPF_PROG_DETACH))
        printf("VIRT FAIL net_detach hook=%u errno=%d\n", hook, errno);
    if (prog >= 0)
        close(prog);
    if (control >= 0)
        close(control);
    if (service >= 0)
        close(service);
    printf("VIRT %s net_%s%d_%s step=%s errno=%d\n", err ? "FAIL" : "PASS",
           connecting ? "connect" : "bind", ipv4 ? 4 : 6,
           type == SOCK_STREAM ? "tcp" : "udp", step, err);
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
    int failed = 0;
    for (int v6 = 0; v6 <= 1; ++v6)
        for (int udp = 0; udp <= 1; ++udp)
            for (int conn = 0; conn <= 1; ++conn)
                failed |= test_case(cg, v6 ? AF_INET6 : AF_INET,
                                    udp ? SOCK_DGRAM : SOCK_STREAM, conn);
    close(cg);
    return failed;
}

int netcheck(void)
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
        puts("VIRT FAIL net_timeout");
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
