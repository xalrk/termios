// Host-linked, with bind and accept wrapped: net.listen switched off while a
// guest bind or accept is between its host call and the record of the
// sockets that reach the network. The switch's pass over that record has
// already run, so the socket is cut off as it is recorded: a UDP socket bound
// to a wildcard port gives the port up and its receives fail with ENETDOWN;
// a connection accepted on a network address is cut off. A TCP socket bound
// to a network address before the switch is refused when it listens after it.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/sock.h"

#define MSG_DONTWAIT_GUEST 0x40

int __real_bind(int fd, const struct sockaddr *addr, socklen_t len);
int __real_accept(int fd, struct sockaddr *addr, socklen_t *len);

// Set: the next wrapped call switches net.listen off once the host call is done.
static int switch_off_after_bind, switch_off_after_accept;

int __wrap_bind(int fd, const struct sockaddr *addr, socklen_t len) {
    int result = __real_bind(fd, addr, len);
    if (switch_off_after_bind) {
        switch_off_after_bind = 0;
        sock_set_net_listen_allowed(false);
    }
    return result;
}

int __wrap_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    int result = __real_accept(fd, addr, len);
    if (switch_off_after_accept) {
        switch_off_after_accept = 0;
        sock_set_net_listen_allowed(false);
    }
    return result;
}

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static addr_t mem;

static addr_t put_sin(addr_t at, in_addr_t addr, uint16_t port) {
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = addr};
    assert(!user_write(at, &sin, sizeof(sin)));
    return at;
}

static uint16_t guest_port(fd_t s) {
    uint32_t len = sizeof(struct sockaddr_in);
    assert(!user_write(mem + 64, &len, sizeof(len)));
    assert(sys_getsockname(s, mem, mem + 64) == 0);
    struct sockaddr_in sin;
    assert(!user_read(mem, &sin, sizeof(sin)));
    return ntohs(sin.sin_port);
}

static bool revoked(fd_t s) {
    struct fd *fd = f_get(s);
    return fd != NULL && __atomic_load_n(&fd->socket.net_revoked, __ATOMIC_ACQUIRE);
}

// A free UDP port on the host.
static uint16_t free_udp_port(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET};
    socklen_t len = sizeof(sin);
    assert(__real_bind(u, (struct sockaddr *) &sin, sizeof(sin)) == 0);
    assert(getsockname(u, (struct sockaddr *) &sin, &len) == 0);
    close(u);
    return ntohs(sin.sin_port);
}

// A non-loopback IPv4 address of this host, or INADDR_NONE.
static in_addr_t network_address(void) {
    struct ifaddrs *list, *i;
    in_addr_t found = INADDR_NONE;
    if (getifaddrs(&list) < 0)
        return found;
    for (i = list; i != NULL; i = i->ifa_next) {
        if (i->ifa_addr == NULL || i->ifa_addr->sa_family != AF_INET)
            continue;
        in_addr_t a = ((struct sockaddr_in *) i->ifa_addr)->sin_addr.s_addr;
        if ((ntohl(a) >> 24) != 127) {
            found = a;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

// A TCP connection from the host to addr:port within a second, or -1.
static int host_connect(in_addr_t addr, uint16_t port) {
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = addr};
    if (connect(c, (struct sockaddr *) &sin, sizeof(sin)) < 0 && errno != EINPROGRESS) {
        close(c);
        return -1;
    }
    struct pollfd p = {.fd = c, .events = POLLOUT};
    int err = 0;
    socklen_t len = sizeof(err);
    if (poll(&p, 1, 1000) != 1 || getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
        close(c);
        return -1;
    }
    return c;
}

static void on_usr1(int sig) {
    (void) sig;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    char root[] = "/tmp/host-net-listen-late-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // The switch inside the accept wakes the threads waiting in accept with
    // SIGUSR1, this one among them, as in the app.
    current->thread = pthread_self();
    struct sigaction sa = {.sa_handler = on_usr1};
    sigaction(SIGUSR1, &sa, NULL);
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    in_addr_t any = htonl(INADDR_ANY);

    // A UDP bind to a wildcard port that saw net.listen on.
    sock_set_net_listen_allowed(true);
    uint16_t udp_port = free_udp_port();
    fd_t udp = sys_socket(AF_INET_, SOCK_DGRAM_, 0);
    assert(udp >= 0);
    switch_off_after_bind = 1;
    check(sys_bind(udp, put_sin(mem, any, udp_port), sizeof(struct sockaddr_in)) == 0,
        "a UDP bind to a wildcard port that saw net.listen on succeeds");
    check(!sock_net_listen_allowed(), "net.listen was switched off during it");
    check(revoked(udp), "the socket is cut off");
    int rebind = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons(udp_port), .sin_addr.s_addr = any};
    check(__real_bind(rebind, (struct sockaddr *) &sin, sizeof(sin)) == 0, "the wildcard UDP port is given up");
    close(rebind);
    check(sys_recvfrom(udp, mem + 256, 16, MSG_DONTWAIT_GUEST, 0, 0) == _ENETDOWN,
        "receives on it fail with ENETDOWN");

    // A connection accepted on a network address just before the switch.
    in_addr_t net = network_address();
    if (net != INADDR_NONE) {
        sock_set_net_listen_allowed(true);
        fd_t wild = sys_socket(AF_INET_, SOCK_STREAM_, 0);
        assert(wild >= 0);
        assert(sys_bind(wild, put_sin(mem, any, 0), sizeof(struct sockaddr_in)) == 0);
        assert(sys_listen(wild, 8) == 0);
        int hc = host_connect(net, guest_port(wild));
        assert(hc >= 0);
        switch_off_after_accept = 1;
        fd_t accepted = sys_accept(wild, 0, 0);
        check(accepted >= 0, "the accept returns the connection");
        check(!sock_net_listen_allowed(), "net.listen was switched off during it");
        check(accepted >= 0 && revoked(accepted) && sys_recvfrom(accepted, mem + 256, 16, 0, 0, 0) == _ENETDOWN,
            "the connection accepted on a network address is cut off");
        close(hc);

        // A TCP socket bound to a network address while net.listen was on,
        // then told to listen after it went off.
        sock_set_net_listen_allowed(true);
        fd_t late = sys_socket(AF_INET_, SOCK_STREAM_, 0);
        assert(late >= 0);
        assert(sys_bind(late, put_sin(mem, net, 0), sizeof(struct sockaddr_in)) == 0);
        uint16_t late_port = guest_port(late);
        sock_set_net_listen_allowed(false);
        check(sys_listen(late, 8) == _EACCES, "listen on a network address after the switch is refused");
        int lc = host_connect(net, late_port);
        check(lc < 0, "the socket never listened on the network");
        if (lc >= 0)
            close(lc);
        // Loopback stays allowed.
        fd_t local = sys_socket(AF_INET_, SOCK_STREAM_, 0);
        assert(local >= 0);
        sock_set_net_listen_allowed(true);
        assert(sys_bind(local, put_sin(mem, htonl(INADDR_LOOPBACK), 0), sizeof(struct sockaddr_in)) == 0);
        sock_set_net_listen_allowed(false);
        check(sys_listen(local, 8) == 0, "listen on loopback after the switch still works");
    } else {
        printf("  note: no network address on this host; the accept and listen cases did not run\n");
    }

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("net-listen-late: %d failure(s)\n", failures);
        return 1;
    }
    puts("net-listen-late-ok");
    return 0;
}
