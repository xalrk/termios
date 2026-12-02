// Socket sends copy the guest's bytes through a bounded host buffer.
// A datagram of 1024 elements of 4 GiB each fails with EMSGSIZE (it used to
// allocate the whole message first); a 4 GiB stream send over 1024 aliased
// 4 MiB elements sends what the socket takes; a datagram whose buffer is
// partly unmapped is not sent at all (EFAULT), by sendto, sendmsg and write.
// run-net-policy.sh checks the emulator's peak memory around this.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int failures;

static void report(const char *what, long got, long want) {
    int ok = got == want;
    printf("%-4s %-44s %ld\n", ok ? "ok" : "FAIL", what, got);
    if (!ok)
        failures++;
}

#define ELEMS 1024
static struct iovec iov[ELEMS];

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const size_t mib4 = 4 << 20;
    char *buf = mmap(NULL, mib4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(buf, 'b', mib4);

    int u = socket(AF_INET, SOCK_DGRAM, 0), r = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(to);
    bind(r, (struct sockaddr *) &to, sizeof(to));
    getsockname(r, (struct sockaddr *) &to, &len);
    fcntl(r, F_SETFL, O_NONBLOCK);

    for (int i = 0; i < ELEMS; i++)
        iov[i] = (struct iovec) {buf, (size_t) 4 << 30};
    struct msghdr msg = {.msg_name = &to, .msg_namelen = sizeof(to), .msg_iov = iov, .msg_iovlen = ELEMS};
    ssize_t n = sendmsg(u, &msg, 0);
    report("datagram of 1024 x 4 GiB: EMSGSIZE", n < 0 ? errno : 0, EMSGSIZE);
    for (int i = 0; i < ELEMS; i++)
        iov[i].iov_len = mib4;
    n = sendmsg(u, &msg, 0);
    report("datagram of 1024 x 4 MiB: EMSGSIZE", n < 0 ? errno : 0, EMSGSIZE);

    // Partly unmapped: the first 4 KiB mapped, the rest not.
    char *part = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(part, 'p', 4096);
    munmap(part + 4096, 65536 - 4096);
    n = sendto(u, part, 8192, 0, (struct sockaddr *) &to, sizeof(to));
    report("sendto, partly unmapped datagram: EFAULT", n < 0 ? errno : 0, EFAULT);
    struct iovec two[2] = {{part, 4096}, {part + 8192, 100}};
    struct msghdr m2 = {.msg_name = &to, .msg_namelen = sizeof(to), .msg_iov = two, .msg_iovlen = 2};
    n = sendmsg(u, &m2, 0);
    report("sendmsg, partly unmapped datagram: EFAULT", n < 0 ? errno : 0, EFAULT);
    connect(u, (struct sockaddr *) &to, sizeof(to));
    n = write(u, part, 8192);
    report("write, partly unmapped datagram: EFAULT", n < 0 ? errno : 0, EFAULT);
    char got[16];
    n = recv(r, got, sizeof(got), 0);
    report("nothing was sent", n < 0 ? errno : 0, EAGAIN);
    n = sendto(u, part, 4096, 0, NULL, 0);
    report("a mapped datagram is sent", n, 4096);

    // A stream: 1024 aliased 4 MiB elements, non-blocking.
    int s[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    fcntl(s[0], F_SETFL, O_NONBLOCK);
    struct msghdr m3 = {.msg_iov = iov, .msg_iovlen = ELEMS};
    n = sendmsg(s[0], &m3, 0);
    printf("%-4s %-44s %zd\n", n > 0 ? "ok" : "FAIL", "stream of 1024 x 4 MiB sends a part", n);
    if (n <= 0)
        failures++;
    if (failures) {
        printf("net-sends-failed %d\n", failures);
        return 1;
    }
    printf("net-sends-ok\n");
    return 0;
}
