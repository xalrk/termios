// epoll_ctl with EPOLLEXCLUSIVE, as Linux takes it: accepted with
// EPOLL_CTL_ADD alone and events among EPOLLIN, EPOLLOUT, EPOLLERR, EPOLLHUP,
// EPOLLWAKEUP and EPOLLET; EINVAL with EPOLL_CTL_MOD, for any MOD of such a
// registration, with other events (EPOLLRDHUP, EPOLLONESHOT) and for an
// epoll descriptor. The registration reports readiness. nginx's workers add
// their listening sockets with EPOLLIN | EPOLLEXCLUSIVE and stopped when it
// failed with EINVAL.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;

static void expect(const char *what, int r, int want_errno) {
    int got = r < 0 ? errno : 0;
    if (got != want_errno) {
        printf("FAIL %s: %s, want %s\n", what, got ? strerror(got) : "0", want_errno ? strerror(want_errno) : "0");
        failures++;
    }
}

static int ctl(int ep, int op, int fd, unsigned events) {
    struct epoll_event e = {.events = events, .data.fd = fd};
    return epoll_ctl(ep, op, fd, &e);
}

// 1 when ep reports fd ready for events within timeout_ms.
static int ready(int ep, int fd, unsigned events, int timeout_ms) {
    struct epoll_event e;
    int n = epoll_wait(ep, &e, 1, timeout_ms);
    return n == 1 && e.data.fd == fd && (e.events & events);
}

int main(void) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof sin;
    if (ls < 0 || bind(ls, (struct sockaddr *) &sin, sizeof sin) < 0 || listen(ls, 8) < 0 ||
            getsockname(ls, (struct sockaddr *) &sin, &len) < 0) {
        perror("listener");
        return 2;
    }

    // Two workers, as nginx has, each with its own epoll.
    int a = epoll_create1(0), b = epoll_create1(0);
    expect("ADD EPOLLIN|EPOLLEXCLUSIVE (first epoll)", ctl(a, EPOLL_CTL_ADD, ls, EPOLLIN | EPOLLEXCLUSIVE), 0);
    expect("ADD EPOLLIN|EPOLLEXCLUSIVE (second epoll)", ctl(b, EPOLL_CTL_ADD, ls, EPOLLIN | EPOLLEXCLUSIVE), 0);
    expect("ADD again", ctl(a, EPOLL_CTL_ADD, ls, EPOLLIN | EPOLLEXCLUSIVE), EEXIST);
    if (ready(a, ls, EPOLLIN, 0) || ready(b, ls, EPOLLIN, 0)) {
        printf("FAIL listener ready with no connection\n");
        failures++;
    }
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *) &sin, sizeof sin) < 0) {
        perror("connect");
        return 2;
    }
    // At least one of the two is told (Linux wakes one or more).
    int told = ready(a, ls, EPOLLIN, 5000) + ready(b, ls, EPOLLIN, 0);
    if (told < 1) {
        printf("FAIL no epoll reported the pending connection\n");
        failures++;
    }
    int s = accept(ls, NULL, NULL);
    expect("accept", s, 0);
    if (s >= 0)
        close(s);
    close(c);

    expect("MOD with EPOLLEXCLUSIVE", ctl(a, EPOLL_CTL_MOD, ls, EPOLLIN | EPOLLEXCLUSIVE), EINVAL);
    expect("MOD of an exclusive registration", ctl(a, EPOLL_CTL_MOD, ls, EPOLLIN), EINVAL);
    expect("DEL of an exclusive registration", epoll_ctl(a, EPOLL_CTL_DEL, ls, NULL), 0);
    expect("ADD without it after DEL", ctl(a, EPOLL_CTL_ADD, ls, EPOLLIN), 0);
    expect("MOD of a plain registration", ctl(a, EPOLL_CTL_MOD, ls, EPOLLIN | EPOLLOUT), 0);
    expect("MOD to EPOLLEXCLUSIVE", ctl(a, EPOLL_CTL_MOD, ls, EPOLLIN | EPOLLEXCLUSIVE), EINVAL);

    int p[2];
    pipe(p);
    int e = epoll_create1(0);
    expect("ADD EPOLLEXCLUSIVE|EPOLLRDHUP", ctl(e, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLRDHUP | EPOLLEXCLUSIVE), EINVAL);
    expect("ADD EPOLLEXCLUSIVE|EPOLLONESHOT", ctl(e, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLONESHOT | EPOLLEXCLUSIVE), EINVAL);
    expect("ADD EPOLLEXCLUSIVE of an epoll", ctl(e, EPOLL_CTL_ADD, a, EPOLLIN | EPOLLEXCLUSIVE), EINVAL);
    expect("ADD EPOLLIN|EPOLLET|EPOLLEXCLUSIVE on a pipe",
           ctl(e, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET | EPOLLEXCLUSIVE), 0);
    expect("ADD EPOLLOUT|EPOLLERR|EPOLLHUP|EPOLLEXCLUSIVE on the write end",
           ctl(e, EPOLL_CTL_ADD, p[1], EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLEXCLUSIVE), 0);
    epoll_ctl(e, EPOLL_CTL_DEL, p[1], NULL);
    if (ready(e, p[0], EPOLLIN, 0)) {
        printf("FAIL empty pipe ready\n");
        failures++;
    }
    write(p[1], "x", 1);
    if (!ready(e, p[0], EPOLLIN, 5000)) {
        printf("FAIL pipe written to, not reported\n");
        failures++;
    }

    printf("epoll-exclusive: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
