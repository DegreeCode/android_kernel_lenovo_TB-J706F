// SPDX-License-Identifier: GPL-2.0-only
/* Exercise writev -> unix_dgram_sendmsg -> security_unix_may_send.
 * Both sockets stay private to this process. No policy or filesystem setup.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

int unix_dgram_test(void)
{
    int fd[2];
    unsigned char message[48], received[48];
    struct iovec parts[] = {{message, 16}, {message + 16, 32}};
    unsigned int i;

    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fd))
        return errno;
    int error = 0;
    for (i = 0; i < 4096; ++i) {
        memset(message, i & 255, sizeof(message));
        memcpy(message, &i, sizeof(i));
        ssize_t sent = writev(fd[0], parts, 2);
        if (sent != (ssize_t)sizeof(message)) {
            error = sent < 0 ? errno : EIO;
            break;
        }
        ssize_t got = read(fd[1], received, sizeof(received));
        if (got != (ssize_t)sizeof(message) || memcmp(message, received, sizeof(message))) {
            error = got < 0 ? errno : EIO;
            break;
        }
    }
    close(fd[0]);
    close(fd[1]);
    printf("UNIX_DGRAM matched=%u errno=%d\n", i, error);
    return error;
}

#ifdef J706F_DGRAM_STANDALONE
int main(void)
{
    return unix_dgram_test() != 0;
}
#endif
