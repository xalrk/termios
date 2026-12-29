// In the guest: the net.listen rule (fs/net_policy.h). Run as
//     net-listen off|on LAN-ADDRESS REMOTE-PORT
// "off" runs under ISH_NET_LISTEN=0, the app's default: wildcard binds and
// listens without a bind end up on loopback and are reachable there and not
// at the host's network address; binds to that address, a link-local address
// or a multicast address fail with EACCES; a TCP socket bound to the wildcard
// address still connects out, keeping its epoll registrations, while one
// that listens refuses to connect; group joins are refused. "on" is the
// command-line runtime's default, where everything listens as before.
// LAN-ADDRESS is one of the host's IPv4 addresses that is not loopback ("-"
// when it has none); REMOTE-PORT a port the test script listens on there.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int failures;
static bool off;
static const char *lan;
static unsigned remote_port;

static void check(const char *what, int ok, const char *detail) {
    printf("%-4s %-58s %s\n", ok ? "ok" : "FAIL", what, detail ? detail : "");
    if (!ok)
        failures++;
}

static void check_errno(const char *what, int got, int want) {
    check(what, got == want, got ? strerror(got) : "success");
}

static socklen_t make_addr(struct sockaddr_storage *ss, const char *text, unsigned port) {
    memset(ss, 0, sizeof(*ss));
    if (strchr(text, ':') != NULL) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *) ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        inet_pton(AF_INET6, text, &in6->sin6_addr);
        return sizeof(*in6);
    }
    struct sockaddr_in *in = (struct sockaddr_in *) ss;
    in->sin_family = AF_INET;
    in->sin_port = htons(port);
    inet_pton(AF_INET, text, &in->sin_addr);
    return sizeof(*in);
}

// The bound address as text, and its port.
static const char *bound(int s, unsigned *port) {
    static char text[INET6_ADDRSTRLEN];
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    strcpy(text, "?");
    if (getsockname(s, (struct sockaddr *) &ss, &len) < 0)
        return text;
    if (ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((struct sockaddr_in *) &ss)->sin_addr, text, sizeof(text));
        *port = ntohs(((struct sockaddr_in *) &ss)->sin_port);
    } else {
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *) &ss)->sin6_addr, text, sizeof(text));
        *port = ntohs(((struct sockaddr_in6 *) &ss)->sin6_port);
    }
    return text;
}

static int bind_to(int s, const char *text, unsigned port) {
    struct sockaddr_storage ss;
    socklen_t len = make_addr(&ss, text, port);
    return bind(s, (struct sockaddr *) &ss, len) < 0 ? errno : 0;
}

// A TCP connection from a new socket, at most 2 s: 0 or the error.
static int tcp_connect_from(int s, const char *text, unsigned port) {
    struct sockaddr_storage ss;
    socklen_t len = make_addr(&ss, text, port);
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    int err = connect(s, (struct sockaddr *) &ss, len) < 0 ? errno : 0;
    if (err == EINPROGRESS) {
        struct pollfd p = {s, POLLOUT, 0};
        socklen_t elen = sizeof(err);
        if (poll(&p, 1, 2000) == 1)
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen);
        else
            err = ETIMEDOUT;
    }
    return err;
}

static int tcp_connect(const char *text, unsigned port) {
    int s = socket(strchr(text, ':') ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    int err = tcp_connect_from(s, text, port);
    close(s);
    return err;
}

// A TCP listener: bound to text:port (no bind with text NULL), listening.
static int tcp_listener(int family, const char *text, unsigned port, int v6only, int *err) {
    int s = socket(family, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (v6only >= 0)
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    *err = text != NULL ? bind_to(s, text, port) : 0;
    if (*err == 0 && listen(s, 8) < 0)
        *err = errno;
    if (*err) {
        close(s);
        return -1;
    }
    return s;
}

// Whether a datagram sent to text:port arrives on u within 500 ms.
static int udp_arrives(int u, const char *text, unsigned port) {
    int s = socket(strchr(text, ':') ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_storage ss;
    socklen_t len = make_addr(&ss, text, port);
    sendto(s, "ping", 4, 0, (struct sockaddr *) &ss, len);
    close(s);
    struct pollfd p = {u, POLLIN, 0};
    if (poll(&p, 1, 500) != 1)
        return 0;
    char buf[16];
    return recv(u, buf, sizeof(buf), 0) == 4;
}

static void tcp_wildcard(void) {
    char what[160];
    unsigned port = 0;
    int err;
    // IPv4 wildcard, a free port.
    int l = tcp_listener(AF_INET, "0.0.0.0", 0, -1, &err);
    check_errno("TCP bind 0.0.0.0:0 and listen", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        snprintf(what, sizeof(what), "getsockname after 0.0.0.0:0 is %s", off ? "127.0.0.1" : "0.0.0.0");
        check(what, strcmp(at, off ? "127.0.0.1" : "0.0.0.0") == 0, at);
        check_errno("connect 127.0.0.1 to it", tcp_connect("127.0.0.1", port), 0);
        if (lan != NULL) {
            snprintf(what, sizeof(what), "connect %s (LAN) to it", lan);
            check_errno(what, tcp_connect(lan, port), off ? ECONNREFUSED : 0);
        }
        close(l);
    }
    // The same port, asked for by number.
    l = tcp_listener(AF_INET, "0.0.0.0", port, -1, &err);
    snprintf(what, sizeof(what), "TCP bind 0.0.0.0:%u (fixed port)", port);
    check_errno(what, err, 0);
    if (l >= 0) {
        unsigned again = 0;
        const char *at = bound(l, &again);
        check("  bound address and port", strcmp(at, off ? "127.0.0.1" : "0.0.0.0") == 0 && again == port, at);
        check_errno("  connect 127.0.0.1 to it", tcp_connect("127.0.0.1", port), 0);
        if (lan != NULL)
            check_errno("  connect the LAN address to it", tcp_connect(lan, port), off ? ECONNREFUSED : 0);
        close(l);
    }
    // Listen without a bind.
    l = tcp_listener(AF_INET, NULL, 0, -1, &err);
    check_errno("TCP listen without bind", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        check("  getsockname", strcmp(at, off ? "127.0.0.1" : "0.0.0.0") == 0, at);
        check_errno("  connect 127.0.0.1 to it", tcp_connect("127.0.0.1", port), 0);
        if (lan != NULL)
            check_errno("  connect the LAN address to it", tcp_connect(lan, port), off ? ECONNREFUSED : 0);
        close(l);
    }
    // IPv6, dual-stack (the default): IPv4 loopback.
    l = tcp_listener(AF_INET6, "::", 0, 0, &err);
    if (l < 0 && err == EAFNOSUPPORT) {
        printf("note: no IPv6\n");
        return;
    }
    check_errno("TCP bind [::]:0, dual-stack", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        check("  getsockname", strcmp(at, off ? "::ffff:127.0.0.1" : "::") == 0, at);
        check_errno("  connect 127.0.0.1 to it", tcp_connect("127.0.0.1", port), 0);
        if (lan != NULL)
            check_errno("  connect the LAN address to it", tcp_connect(lan, port), off ? ECONNREFUSED : 0);
        close(l);
    }
    // IPv6 only: ::1.
    l = tcp_listener(AF_INET6, "::", 0, 1, &err);
    check_errno("TCP bind [::]:0, IPv6 only", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        check("  getsockname", strcmp(at, off ? "::1" : "::") == 0, at);
        check_errno("  connect ::1 to it", tcp_connect("::1", port), 0);
        close(l);
    }
    // The IPv4-mapped wildcard.
    l = tcp_listener(AF_INET6, "::ffff:0.0.0.0", 0, 0, &err);
    check_errno("TCP bind [::ffff:0.0.0.0]:0", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        check("  getsockname", strcmp(at, off ? "::ffff:127.0.0.1" : "::ffff:0.0.0.0") == 0, at);
        check_errno("  connect 127.0.0.1 to it", tcp_connect("127.0.0.1", port), 0);
        close(l);
    }
    // Loopback, as asked.
    l = tcp_listener(AF_INET, "127.0.0.1", 0, -1, &err);
    check_errno("TCP bind 127.0.0.1:0", err, 0);
    if (l >= 0) {
        const char *at = bound(l, &port);
        check("  getsockname", strcmp(at, "127.0.0.1") == 0, at);
        close(l);
    }
}

static void refusals(void) {
    char what[160];
    const char *refused[] = {"169.254.7.7", "224.0.0.251", "fe80::1", NULL};
    for (int type = SOCK_STREAM; type <= SOCK_DGRAM; type++) {
        const char *kind = type == SOCK_STREAM ? "TCP" : "UDP";
        if (lan != NULL) {
            int s = socket(AF_INET, type, 0);
            snprintf(what, sizeof(what), "%s bind %s:0 (LAN)", kind, lan);
            check_errno(what, bind_to(s, lan, 0), off ? EACCES : 0);
            close(s);
            char mapped[64];
            snprintf(mapped, sizeof(mapped), "::ffff:%s", lan);
            s = socket(AF_INET6, type, 0);
            snprintf(what, sizeof(what), "%s bind [%s]:0", kind, mapped);
            check_errno(what, bind_to(s, mapped, 0), off ? EACCES : 0);
            close(s);
        }
        // Addresses the host does not have: refused before the host is
        // asked while off.
        for (int i = 0; off && refused[i] != NULL; i++) {
            int s = socket(strchr(refused[i], ':') ? AF_INET6 : AF_INET, type, 0);
            snprintf(what, sizeof(what), "%s bind %s:8000", kind, refused[i]);
            check_errno(what, bind_to(s, refused[i], 8000), EACCES);
            close(s);
        }
    }
}

static void udp(void) {
    char what[160];
    unsigned port = 0;
    // A fixed port on the wildcard address: a server.
    int probe = socket(AF_INET, SOCK_DGRAM, 0);
    bind_to(probe, "127.0.0.1", 0);
    bound(probe, &port);
    close(probe);
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    snprintf(what, sizeof(what), "UDP bind 0.0.0.0:%u", port);
    check_errno(what, bind_to(u, "0.0.0.0", port), 0);
    unsigned again = 0;
    const char *at = bound(u, &again);
    check("  getsockname", strcmp(at, off ? "127.0.0.1" : "0.0.0.0") == 0 && again == port, at);
    check("  a datagram to 127.0.0.1 arrives", udp_arrives(u, "127.0.0.1", port), NULL);
    if (lan != NULL)
        check(off ? "  a datagram to the LAN address does not" : "  a datagram to the LAN address arrives",
              udp_arrives(u, lan, port) == !off, NULL);
    // A group join: receiving from the network.
    struct ip_mreq mreq = {0};
    inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
    int err = setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0 ? errno : 0;
    // On: the join is not passed to the host, but refused as an option the
    // runtime does not have.
    check_errno("  join 224.0.0.251", err, off ? EACCES : ENOPROTOOPT);
    close(u);
    // IPv6 dual-stack.
    u = socket(AF_INET6, SOCK_DGRAM, 0);
    if (u >= 0 && bind_to(u, "::", port) == 0) {
        at = bound(u, &again);
        check("UDP bind [::] fixed port, getsockname", strcmp(at, off ? "::ffff:127.0.0.1" : "::") == 0, at);
        check("  a datagram to 127.0.0.1 arrives", udp_arrives(u, "127.0.0.1", port), NULL);
    } else {
        check("UDP bind [::] fixed port", 0, strerror(errno));
    }
    close(u);
    // Port 0: what every UDP client has; kept.
    u = socket(AF_INET, SOCK_DGRAM, 0);
    check_errno("UDP bind 0.0.0.0:0 (a client's address)", bind_to(u, "0.0.0.0", 0), 0);
    at = bound(u, &again);
    check("  getsockname", strcmp(at, "0.0.0.0") == 0, at);
    close(u);
}

static void outgoing(void) {
    if (lan == NULL || remote_port == 0) {
        printf("note: no LAN address; outgoing checks skipped\n");
        return;
    }
    char what[160];
    // Bound to the wildcard address first, then connecting out.
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, 1 /* TCP_NODELAY */, &one, sizeof(one));
    check_errno("TCP bind 0.0.0.0:0, then connect out", bind_to(s, "0.0.0.0", 0), 0);
    snprintf(what, sizeof(what), "  connect %s:%u", lan, remote_port);
    check_errno(what, tcp_connect_from(s, lan, remote_port), 0);
    int nodelay = 0;
    socklen_t len = sizeof(nodelay);
    getsockopt(s, IPPROTO_TCP, 1, &nodelay, &len);
    check("  TCP_NODELAY kept", nodelay != 0, NULL);
    unsigned port = 0;
    const char *at = bound(s, &port);
    check("  local address is the LAN address", strcmp(at, lan) == 0, at);
    close(s);
    // Registered in epoll before connecting out: the registration stays when
    // the narrowed socket is replaced.
    s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLOUT, .data.fd = s};
    check_errno("TCP bind 0.0.0.0:0, add to epoll, then connect out", bind_to(s, "0.0.0.0", 0), 0);
    check("  epoll_ctl ADD", epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev) == 0, NULL);
    struct sockaddr_storage to;
    socklen_t to_len = make_addr(&to, lan, remote_port);
    int err = connect(s, (struct sockaddr *) &to, to_len) < 0 ? errno : 0;
    check("  connect starts", err == 0 || err == EINPROGRESS, err ? strerror(err) : "success");
    struct epoll_event got = {0};
    int n = epoll_wait(ep, &got, 1, 2000);
    snprintf(what, sizeof(what), "%d event(s), events %#x", n, n == 1 ? got.events : 0);
    check("  epoll reports it writable", n == 1 && (got.events & EPOLLOUT) && got.data.fd == s, what);
    err = 0;
    len = sizeof(err);
    getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
    check_errno("  connected", err, 0);
    close(ep);
    close(s);
    // A listener bound to the wildcard address does not connect out, and
    // keeps listening.
    s = socket(AF_INET, SOCK_STREAM, 0);
    check_errno("TCP bind 0.0.0.0:0, listen, then connect out", bind_to(s, "0.0.0.0", 0), 0);
    check("  listen", listen(s, 4) == 0, NULL);
    err = connect(s, (struct sockaddr *) &to, to_len) < 0 ? errno : 0;
    check_errno("  connect fails with EISCONN", err, EISCONN);
    port = 0;
    bound(s, &port);
    check_errno("  connect 127.0.0.1 to the listener", tcp_connect("127.0.0.1", port), 0);
    close(s);
    // A blocking connect out that fails leaves the socket bound to the
    // wildcard address and able to listen (on Linux): it does not then listen
    // there while net.listen is off. The port, taken from loopback, has no
    // listener.
    int t = socket(AF_INET, SOCK_STREAM, 0);
    unsigned closed_port = 0;
    bind_to(t, "127.0.0.1", 0);
    bound(t, &closed_port);
    close(t);
    s = socket(AF_INET, SOCK_STREAM, 0);
    check_errno("TCP bind 0.0.0.0:0, connect out to a closed port", bind_to(s, "0.0.0.0", 0), 0);
    snprintf(what, sizeof(what), "  connect %s:%u is refused", lan, closed_port);
    to_len = make_addr(&to, lan, closed_port);
    check_errno(what, connect(s, (struct sockaddr *) &to, to_len) < 0 ? errno : 0, ECONNREFUSED);
    check_errno("  then listen", listen(s, 4) < 0 ? errno : 0, off ? EACCES : 0);
    close(s);
    s = socket(AF_INET6, SOCK_STREAM, 0);
    char mapped[64];
    snprintf(mapped, sizeof(mapped), "::ffff:%s", lan);
    check_errno("TCP bind [::]:0, then connect out", bind_to(s, "::", 0), 0);
    check_errno("  connect the mapped LAN address", tcp_connect_from(s, mapped, remote_port), 0);
    close(s);
    // No bind at all.
    check_errno("TCP connect out without bind", tcp_connect(lan, remote_port), 0);
    // UDP to the network from a client socket.
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    bind_to(u, "0.0.0.0", 0);
    struct sockaddr_storage ss;
    socklen_t sl = make_addr(&ss, lan, remote_port);
    check("UDP bind 0.0.0.0:0, then send to the LAN address",
          sendto(u, "x", 1, 0, (struct sockaddr *) &ss, sl) == 1, NULL);
    close(u);
}

static void unix_socket(void) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un un = {.sun_family = AF_UNIX};
    snprintf(un.sun_path, sizeof(un.sun_path), "/tmp/net-listen-%d.sock", getpid());
    unlink(un.sun_path);
    int err = bind(s, (struct sockaddr *) &un, sizeof(un)) < 0 || listen(s, 1) < 0 ? errno : 0;
    check_errno("Unix socket bind and listen", err, 0);
    close(s);
    unlink(un.sun_path);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3 || (strcmp(argv[1], "off") != 0 && strcmp(argv[1], "on") != 0)) {
        fprintf(stderr, "usage: net-listen off|on LAN-ADDRESS [REMOTE-PORT]\n");
        return 2;
    }
    off = strcmp(argv[1], "off") == 0;
    lan = strcmp(argv[2], "-") != 0 ? argv[2] : NULL;
    remote_port = argc > 3 ? (unsigned) atoi(argv[3]) : 0;
    printf("net.listen %s, LAN address %s\n", off ? "off" : "on", lan ? lan : "none");
    tcp_wildcard();
    refusals();
    udp();
    outgoing();
    unix_socket();
    if (failures) {
        printf("net-listen-failed %d\n", failures);
        return 1;
    }
    printf("net-listen-ok\n");
    return 0;
}
