// In the guest: a connection to a device-service port of the phone itself
// (lockdownd's 62078 on loopback) is refused at once, even with something
// listening there, while ordinary loopback works. Datagrams to that port
// fail with EPERM, and so do link-local forms of the phone's own addresses.
// With "vpn", run-net-policy.sh gives the host an address in 10.7.0.0/24
// while this waits: a UDP socket connected before must not send after.
// The classifier itself is tested in net-policy-unit.c.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *what, int got, int want) {
    printf("%-4s %-40s %s\n", got == want ? "ok" : "FAIL", what, got ? strerror(got) : "ok");
    if (got != want)
        failures++;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int listener(int family, unsigned port, unsigned *bound) {
    int s = socket(family, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_storage ss = {0};
    socklen_t len;
    if (family == AF_INET) {
        struct sockaddr_in *in = (struct sockaddr_in *) &ss;
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        len = sizeof(*in);
    } else {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *) &ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        in6->sin6_addr = in6addr_loopback;
        len = sizeof(*in6);
    }
    if (bind(s, (struct sockaddr *) &ss, len) < 0 || listen(s, 4) < 0) {
        close(s);
        return -1;
    }
    getsockname(s, (struct sockaddr *) &ss, &len);
    *bound = ntohs(family == AF_INET ? ((struct sockaddr_in *) &ss)->sin_port : ((struct sockaddr_in6 *) &ss)->sin6_port);
    return s;
}

static int connect_to(int family, const char *text, unsigned port) {
    int s = socket(family, SOCK_STREAM, 0);
    struct sockaddr_storage ss = {0};
    socklen_t len;
    if (family == AF_INET) {
        struct sockaddr_in *in = (struct sockaddr_in *) &ss;
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        inet_pton(AF_INET, text, &in->sin_addr);
        len = sizeof(*in);
    } else {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *) &ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        inet_pton(AF_INET6, text, &in6->sin6_addr);
        len = sizeof(*in6);
    }
    int r = connect(s, (struct sockaddr *) &ss, len);
    int err = r < 0 ? errno : 0;
    close(s);
    return err;
}

// Non-blocking, at most 2 s: without the policy such a connect may wait
// for a host that never answers.
static int connect6_scoped(const char *text, unsigned port, unsigned scope) {
    int s = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in6 in6 = {.sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_scope_id = scope};
    inet_pton(AF_INET6, text, &in6.sin6_addr);
    int r = connect(s, (struct sockaddr *) &in6, sizeof(in6));
    int err = r < 0 ? errno : 0;
    if (err == EINPROGRESS) {
        struct pollfd p = {s, POLLOUT, 0};
        socklen_t len = sizeof(err);
        if (poll(&p, 1, 2000) == 1)
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
        else
            err = ETIMEDOUT;
    }
    close(s);
    return err;
}

// Connected before the loopback VPN came up, sending after.
static int vpn(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(9)};
    inet_pton(AF_INET, "10.7.0.1", &to.sin_addr);
    report("connect UDP 10.7.0.1:9, no VPN", connect(u, (struct sockaddr *) &to, sizeof(to)) < 0 ? errno : 0, 0);
    printf("connected\n");
    char line[16];
    if (fgets(line, sizeof(line), stdin) == NULL)
        return 2;
    ssize_t n = send(u, "x", 1, 0);
    report("send on it with the VPN up", n < 0 ? errno : 0, EPERM);
    n = write(u, "x", 1);
    report("write on it with the VPN up", n < 0 ? errno : 0, EPERM);
    n = sendto(u, "x", 1, 0, NULL, 0);
    report("sendto without an address", n < 0 ? errno : 0, EPERM);
    report("connect TCP 10.7.0.1:80 with the VPN up", connect_to(AF_INET, "10.7.0.1", 80), ECONNREFUSED);
    report("connect TCP ::ffff:10.7.0.1:80", connect_to(AF_INET6, "::ffff:10.7.0.1", 80), ECONNREFUSED);
    close(u);
    puts(failures ? "net-policy-failed" : "net-policy-ok");
    return failures != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "vpn") == 0)
        return vpn();
    unsigned port = 0;
    int l4 = listener(AF_INET, 62078, &port);
    if (l4 < 0)
        printf("note: no listener on 127.0.0.1:62078 (%s)\n", strerror(errno));
    double start = now();
    report("connect 127.0.0.1:62078 (listening)", connect_to(AF_INET, "127.0.0.1", 62078), ECONNREFUSED);
    report("connect ::ffff:127.0.0.1:62078", connect_to(AF_INET6, "::ffff:127.0.0.1", 62078), ECONNREFUSED);
    report("connect 127.0.0.1:62078 again", connect_to(AF_INET, "127.0.0.1", 62078), ECONNREFUSED);
    double took = now() - start;
    printf("%-4s refused in %.3f s\n", took < 2 ? "ok" : "FAIL", took);
    if (took >= 2)
        failures++;
    report("connect [fe80::1%1]:62078", connect6_scoped("fe80::1", 62078, 1), ECONNREFUSED);
    report("connect [fe80:1::1%1]:62078", connect6_scoped("fe80:1::1", 62078, 1), ECONNREFUSED);
    report("connect [fe80::1234%2]:62078", connect6_scoped("fe80::1234", 62078, 2), ECONNREFUSED);
    unsigned other = 0;
    int lo = listener(AF_INET, 0, &other);
    report("connect 127.0.0.1 to another port", lo < 0 ? errno : connect_to(AF_INET, "127.0.0.1", other), 0);
    unsigned other6 = 0;
    int lo6 = listener(AF_INET6, 0, &other6);
    if (lo6 >= 0)
        report("connect ::1 to another port", connect_to(AF_INET6, "::1", other6), 0);
    else
        printf("note: no IPv6 loopback\n");

    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(62078)};
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ssize_t n = sendto(u, "x", 1, 0, (struct sockaddr *) &to, sizeof(to));
    report("sendto 127.0.0.1:62078", n < 0 ? errno : 0, EPERM);
    struct iovec iov = {"x", 1};
    struct msghdr msg = {.msg_name = &to, .msg_namelen = sizeof(to), .msg_iov = &iov, .msg_iovlen = 1};
    n = sendmsg(u, &msg, 0);
    report("sendmsg 127.0.0.1:62078", n < 0 ? errno : 0, EPERM);
    to.sin_port = htons(other ? other : 9);
    n = sendto(u, "x", 1, 0, (struct sockaddr *) &to, sizeof(to));
    report("sendto 127.0.0.1, another port", n < 0 ? errno : 0, 0);
    close(u);
    if (l4 >= 0) close(l4);
    if (lo >= 0) close(lo);
    if (lo6 >= 0) close(lo6);
    if (failures) {
        printf("net-policy-failed %d\n", failures);
        return 1;
    }
    printf("net-policy-ok\n");
    return 0;
}
