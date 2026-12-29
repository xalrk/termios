// setsockopt and getsockopt TCP_CORK, as on Linux: on a TCP socket the
// option is set by any nonzero int and read back as 0 or 1 (in as many of an
// int's bytes as the caller asks for); an option shorter than an int fails
// with EINVAL; data written while corked reaches the peer once the cork is
// taken out. On a UDP or AF_UNIX socket both calls fail: run_kernel_fixes.sh
// requires the guest to print the same errors as the host kernel. nginx
// corks each response and stopped answering when this failed with EINVAL.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;

static const char *err_name(int e) {
    switch (e) {
    case 0: return "0";
    case EINVAL: return "EINVAL";
    case ENOPROTOOPT: return "ENOPROTOOPT";
    case EOPNOTSUPP: return "EOPNOTSUPP";
    case EBADF: return "EBADF";
    case ENOTSOCK: return "ENOTSOCK";
    default: return strerror(e);
    }
}

static int set_cork(int s, int value, socklen_t len) {
    errno = 0;
    return setsockopt(s, IPPROTO_TCP, TCP_CORK, &value, len) < 0 ? errno : 0;
}

// The value read back with an int-sized buffer, or -errno.
static int get_cork(int s) {
    int value = 7;
    socklen_t len = sizeof value;
    if (getsockopt(s, IPPROTO_TCP, TCP_CORK, &value, &len) < 0)
        return -errno;
    if (len != sizeof value) {
        printf("FAIL TCP_CORK read back in %u bytes\n", (unsigned) len);
        failures++;
    }
    return value;
}

static void expect(const char *what, int got, int want) {
    if (got != want) {
        printf("FAIL %s: %d, want %d\n", what, got, want);
        failures++;
    }
}

static void tcp(void) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t sin_len = sizeof sin;
    if (bind(ls, (struct sockaddr *) &sin, sizeof sin) < 0 || listen(ls, 1) < 0 ||
            getsockname(ls, (struct sockaddr *) &sin, &sin_len) < 0) {
        perror("listener");
        failures++;
        return;
    }
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *) &sin, sizeof sin) < 0) {
        perror("connect");
        failures++;
        return;
    }
    int peer = accept(ls, NULL, NULL);

    expect("TCP_CORK at first", get_cork(c), 0);
    expect("set TCP_CORK 1", set_cork(c, 1, sizeof(int)), 0);
    expect("TCP_CORK after 1", get_cork(c), 1);
    expect("set TCP_CORK 0", set_cork(c, 0, sizeof(int)), 0);
    expect("TCP_CORK after 0", get_cork(c), 0);
    expect("set TCP_CORK 5", set_cork(c, 5, sizeof(int)), 0);
    expect("TCP_CORK after 5", get_cork(c), 1);
    unsigned char byte = 9;
    socklen_t len = 1;
    expect("one-byte getsockopt", getsockopt(c, IPPROTO_TCP, TCP_CORK, &byte, &len), 0);
    expect("one-byte getsockopt length", (int) len, 1);
    expect("one-byte getsockopt value", byte, 1);
    expect("set TCP_CORK with 2 bytes", set_cork(c, 0, 2), EINVAL);
    expect("TCP_CORK after the short set", get_cork(c), 1);

    // Corked, then uncorked: the bytes arrive.
    char out[100];
    memset(out, 'n', sizeof out);
    write(c, out, sizeof out);
    expect("uncork", set_cork(c, 0, sizeof(int)), 0);
    struct pollfd p = {peer, POLLIN, 0};
    int got = 0;
    char in[200];
    while (got < (int) sizeof out && poll(&p, 1, 5000) == 1) {
        ssize_t n = read(peer, in, sizeof in);
        if (n <= 0)
            break;
        got += (int) n;
    }
    expect("bytes received after the cork came out", got, (int) sizeof out);

    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    if (s6 >= 0) {
        expect("IPv6 set TCP_CORK 1", set_cork(s6, 1, sizeof(int)), 0);
        expect("IPv6 TCP_CORK after 1", get_cork(s6), 1);
        close(s6);
    }
    close(peer);
    close(c);
    close(ls);
    printf("tcp: done\n");
}

// Both calls fail; the errors are printed for the comparison with the host.
static void not_tcp(const char *kind, int s) {
    int set = set_cork(s, 1, sizeof(int));
    int get = get_cork(s);
    printf("%s: setsockopt %s, getsockopt %s\n", kind, err_name(set), get < 0 ? err_name(-get) : "succeeded");
    if (set != ENOPROTOOPT && set != EOPNOTSUPP) {
        printf("FAIL %s setsockopt TCP_CORK: %s\n", kind, err_name(set));
        failures++;
    }
    if (get != -ENOPROTOOPT && get != -EOPNOTSUPP) {
        printf("FAIL %s getsockopt TCP_CORK: %d\n", kind, get);
        failures++;
    }
    close(s);
}

int main(void) {
    tcp();
    not_tcp("UDP", socket(AF_INET, SOCK_DGRAM, 0));
    not_tcp("AF_UNIX stream", socket(AF_UNIX, SOCK_STREAM, 0));
    not_tcp("AF_UNIX datagram", socket(AF_UNIX, SOCK_DGRAM, 0));
    printf("tcp-cork: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
