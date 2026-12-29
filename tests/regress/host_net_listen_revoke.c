// Host-linked: switching the net.listen permission off cuts off the guest
// sockets it let reach the network while it was on. A listener on the
// wildcard address stops listening (a blocked accept ends with EINVAL, and
// its port refuses connections); a UDP socket bound to a wildcard port gives
// the port up and its blocked receive ends with ENETDOWN; a connection
// accepted on a network address is cut off too. Loopback listeners, sockets
// accepted over loopback, UDP clients and outgoing connections stay.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/sock.h"

#define MSG_DONTWAIT_GUEST 0x40

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static addr_t mem;
static struct task *task;

static addr_t put_sin(addr_t at, in_addr_t addr, uint16_t port) {
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = addr};
    // The guest's family is two bytes; a Mac has a length in the first.
    *(uint16_t *) &sin = AF_INET_;
    assert(!user_write(at, &sin, sizeof(sin)));
    return at;
}

static fd_t guest_socket(int type, in_addr_t addr, uint16_t port, bool listen) {
    fd_t s = sys_socket(AF_INET_, type, 0);
    assert(s >= 0);
    assert(sys_bind(s, put_sin(mem, addr, port), sizeof(struct sockaddr_in)) == 0);
    if (listen)
        assert(sys_listen(s, 8) == 0);
    return s;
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

// A TCP connection from the host to addr:port within a second, or -1.
static int host_connect(in_addr_t addr, uint16_t port) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(c, F_SETFL, O_NONBLOCK);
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

// A free UDP port on the host.
static uint16_t free_udp_port(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET};
    socklen_t len = sizeof(sin);
    assert(bind(u, (struct sockaddr *) &sin, sizeof(sin)) == 0);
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

struct waiter {
    fd_t fd;
    bool accept;
    int result;
    pthread_t thread;
    atomic_bool done;
};

static void *waiter_main(void *arg) {
    struct waiter *w = arg;
    current = task;
    if (w->accept) {
        current->thread = pthread_self(); // the wake-up signal goes here
        w->result = sys_accept(w->fd, 0, 0);
    } else {
        w->result = sys_recvfrom(w->fd, mem + 256, 16, 0, 0, 0);
    }
    atomic_store(&w->done, true);
    return NULL;
}

static bool join_within(struct waiter *w, int seconds) {
    for (int ms = 0; !atomic_load(&w->done); ms++) {
        if (ms == seconds * 1000)
            return false;
        usleep(1000);
    }
    return pthread_join(w->thread, NULL) == 0;
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-net-listen-revoke-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    task = current;
    sock_set_net_listen_allowed(true);
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    in_addr_t any = htonl(INADDR_ANY), lo = htonl(INADDR_LOOPBACK);

    fd_t wild = guest_socket(SOCK_STREAM_, any, 0, true);
    fd_t local = guest_socket(SOCK_STREAM_, lo, 0, true);
    uint16_t udp_port = free_udp_port();
    fd_t udp = guest_socket(SOCK_DGRAM_, any, udp_port, false);
    fd_t udp_client = guest_socket(SOCK_DGRAM_, any, 0, false);
    uint16_t wild_port = guest_port(wild), local_port = guest_port(local);

    int hc = host_connect(lo, wild_port);
    assert(hc >= 0);
    fd_t over_loopback = sys_accept(wild, 0, 0);
    assert(over_loopback >= 0);

    in_addr_t net = network_address();
    fd_t over_network = -1, outgoing = -1;
    int hc_net = -1;
    if (net != INADDR_NONE) {
        hc_net = host_connect(net, wild_port);
        assert(hc_net >= 0);
        over_network = sys_accept(wild, 0, 0);
        assert(over_network >= 0);
        outgoing = sys_socket(AF_INET_, SOCK_STREAM_, 0);
        assert(outgoing >= 0);
        assert(sys_connect(outgoing, put_sin(mem, net, wild_port), sizeof(struct sockaddr_in)) == 0);
        fd_t outgoing_peer = sys_accept(wild, 0, 0);
        assert(outgoing_peer >= 0);
    } else {
        printf("  note: no network address on this host; accepted network connections not checked\n");
    }

    // Two threads of the task wait: in accept on the wildcard listener and
    // in a blocking receive on the UDP socket.
    struct waiter acceptor = {.fd = wild, .accept = true}, receiver = {.fd = udp, .accept = false};
    assert(pthread_create(&acceptor.thread, NULL, waiter_main, &acceptor) == 0);
    assert(pthread_create(&receiver.thread, NULL, waiter_main, &receiver) == 0);
    struct timespec settle = {0, 300 * 1000000};
    nanosleep(&settle, NULL);

    sock_set_net_listen_allowed(false);

    bool accept_done = join_within(&acceptor, 5), recv_done = join_within(&receiver, 5);
    current = task;
    char what[200];
    snprintf(what, sizeof(what), "a blocked accept on the wildcard listener ends (%s, %d)",
        accept_done ? "returned" : "still waiting", accept_done ? acceptor.result : 0);
    check(accept_done && acceptor.result == _EINVAL, what);
    snprintf(what, sizeof(what), "a blocked receive on the wildcard UDP port ends (%s, %d)",
        recv_done ? "returned" : "still waiting", recv_done ? receiver.result : 0);
    check(recv_done && receiver.result == _ENETDOWN, what);
    if (!accept_done || !recv_done) {
        printf("net-listen-revoke: %d failure(s)\n", failures);
        _exit(1);
    }

    int again = host_connect(lo, wild_port);
    check(again < 0, "the wildcard listener's port refuses connections");
    if (again >= 0)
        close(again);
    int rebind = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_port = htons(udp_port), .sin_addr.s_addr = any};
    check(bind(rebind, (struct sockaddr *) &sin, sizeof(sin)) == 0, "the wildcard UDP port is given up");
    close(rebind);
    check(sys_recvfrom(udp, mem + 256, 16, MSG_DONTWAIT_GUEST, 0, 0) == _ENETDOWN,
        "receives on the UDP socket fail with ENETDOWN");

    int hc_local = host_connect(lo, local_port);
    check(hc_local >= 0 && sys_accept(local, 0, 0) >= 0, "the loopback listener still accepts");
    assert(!user_write(mem + 256, "x", 1));
    check(!revoked(over_loopback) && sys_sendto(over_loopback, mem + 256, 1, 0, 0, 0) == 1,
        "a connection accepted over loopback still sends");
    check(!revoked(udp_client), "a UDP client bound to port 0 is left alone");
    if (net != INADDR_NONE) {
        check(revoked(over_network) && sys_recvfrom(over_network, mem + 256, 16, 0, 0, 0) == _ENETDOWN,
            "a connection accepted on a network address is cut off");
        check(!revoked(outgoing), "an outgoing connection is left alone");
    }

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("net-listen-revoke: %d failure(s)\n", failures);
        return 1;
    }
    puts("net-listen-revoke-ok");
    return 0;
}
