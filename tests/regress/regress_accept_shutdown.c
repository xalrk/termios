// shutdown() as Linux servers use it to stop their own threads: a thread
// blocked in accept() on a listener ends with EINVAL once another thread
// calls shutdown(SHUT_RDWR) or shutdown(SHUT_RD) on it, later accepts fail
// the same way, and new connections are refused; SHUT_WR alone leaves a
// listener as it is. A thread blocked in recv() or read() on a connected
// socket returns 0 after shutdown(SHUT_RD). Darwin refuses shutdown() on a
// listener with ENOTCONN and wakes nothing, so the emulator does it itself;
// this checks that it does on any host.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WAKE_MS 1000

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static void on_alarm(int sig) {
    (void) sig;
    static const char msg[] = "  FAIL  a blocked call was never woken\naccept-shutdown: hung\n";
    write(1, msg, sizeof(msg) - 1);
    _exit(1);
}

static int tcp_listener(struct sockaddr_in *at) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    memset(at, 0, sizeof(*at));
    at->sin_family = AF_INET;
    at->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(*at);
    if (s < 0 || bind(s, (struct sockaddr *) at, sizeof(*at)) < 0 || listen(s, 4) < 0 ||
            getsockname(s, (struct sockaddr *) at, &len) < 0) {
        printf("  FAIL  loopback listener: %s\n", strerror(errno));
        exit(1);
    }
    return s;
}

static int tcp_connect(const struct sockaddr_in *at) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    int err = connect(c, (const struct sockaddr *) at, sizeof(*at)) < 0 ? errno : 0;
    close(c);
    return err;
}

struct blocked {
    int fd;
    int use_read;
    int result;
    int err;
    long ended;
};

static void *accept_thread(void *arg) {
    struct blocked *b = arg;
    errno = 0;
    b->result = accept(b->fd, NULL, NULL);
    b->err = errno;
    b->ended = now_ms();
    return NULL;
}

static void *recv_thread(void *arg) {
    struct blocked *b = arg;
    char c;
    errno = 0;
    b->result = b->use_read ? (int) read(b->fd, &c, 1) : (int) recv(b->fd, &c, 1, 0);
    b->err = errno;
    b->ended = now_ms();
    return NULL;
}

// A thread blocks in accept(); shutdown(how) from this thread ends it.
static void listener_shutdown(int how, const char *name) {
    char what[160];
    struct sockaddr_in at;
    int s = tcp_listener(&at);
    struct blocked b = {.fd = s};
    pthread_t t;
    pthread_create(&t, NULL, accept_thread, &b);
    sleep_ms(200);
    long t0 = now_ms();
    int r = shutdown(s, how);
    snprintf(what, sizeof(what), "TCP listener: shutdown(%s) succeeds (got %d, %s)", name, r, strerror(errno));
    check(r == 0, what);
    alarm(5);
    pthread_join(t, NULL);
    alarm(0);
    snprintf(what, sizeof(what), "TCP listener: shutdown(%s) ends the blocked accept with EINVAL (got %d, %s, after %ld ms)",
        name, b.result, strerror(b.err), b.ended - t0);
    check(b.result == -1 && b.err == EINVAL && b.ended - t0 < WAKE_MS, what);
    errno = 0;
    r = accept(s, NULL, NULL);
    snprintf(what, sizeof(what), "TCP listener: a later accept fails with EINVAL (got %d, %s)", r, strerror(errno));
    check(r == -1 && errno == EINVAL, what);
    r = tcp_connect(&at);
    snprintf(what, sizeof(what), "TCP listener: new connections are refused (got %s)", strerror(r));
    check(r == ECONNREFUSED, what);
    close(s);
}

static void listener_shut_wr(void) {
    struct sockaddr_in at;
    int s = tcp_listener(&at);
    check(shutdown(s, SHUT_WR) == 0, "TCP listener: shutdown(SHUT_WR) succeeds");
    int c = socket(AF_INET, SOCK_STREAM, 0);
    int ok = connect(c, (struct sockaddr *) &at, sizeof(at)) == 0;
    int n = ok ? accept(s, NULL, NULL) : -1;
    check(ok && n >= 0, "TCP listener: after shutdown(SHUT_WR) it still accepts");
    if (n >= 0)
        close(n);
    close(c);
    close(s);
}

static void unix_listener_shutdown(void) {
    char what[160];
    struct sockaddr_un un = {.sun_family = AF_UNIX};
    snprintf(un.sun_path, sizeof(un.sun_path), "/tmp/regress-accept-shutdown-%d.sock", (int) getpid());
    unlink(un.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(s, (struct sockaddr *) &un, sizeof(un)) < 0 || listen(s, 4) < 0) {
        printf("  FAIL  Unix listener: %s\n", strerror(errno));
        failures++;
        close(s);
        return;
    }
    struct blocked b = {.fd = s};
    pthread_t t;
    pthread_create(&t, NULL, accept_thread, &b);
    sleep_ms(200);
    long t0 = now_ms();
    check(shutdown(s, SHUT_RDWR) == 0, "Unix listener: shutdown(SHUT_RDWR) succeeds");
    alarm(5);
    pthread_join(t, NULL);
    alarm(0);
    snprintf(what, sizeof(what), "Unix listener: shutdown ends the blocked accept with EINVAL (got %d, %s, after %ld ms)",
        b.result, strerror(b.err), b.ended - t0);
    check(b.result == -1 && b.err == EINVAL && b.ended - t0 < WAKE_MS, what);
    close(s);
    unlink(un.sun_path);
}

// A thread blocks reading a connected socket; shutdown(SHUT_RD) ends it
// with end of file.
static void connected_shut_rd(int use_read) {
    char what[160];
    const char *call = use_read ? "read" : "recv";
    struct sockaddr_in at;
    int s = tcp_listener(&at);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *) &at, sizeof(at)) < 0) {
        printf("  FAIL  connect: %s\n", strerror(errno));
        failures++;
        close(c);
        close(s);
        return;
    }
    int n = accept(s, NULL, NULL);
    struct blocked b = {.fd = c, .use_read = use_read};
    pthread_t t;
    pthread_create(&t, NULL, recv_thread, &b);
    sleep_ms(200);
    long t0 = now_ms();
    snprintf(what, sizeof(what), "connected socket: shutdown(SHUT_RD) during a blocked %s succeeds", call);
    check(shutdown(c, SHUT_RD) == 0, what);
    alarm(5);
    pthread_join(t, NULL);
    alarm(0);
    snprintf(what, sizeof(what), "connected socket: the blocked %s returns 0 (got %d, %s, after %ld ms)",
        call, b.result, b.result < 0 ? strerror(b.err) : "ok", b.ended - t0);
    check(b.result == 0 && b.ended - t0 < WAKE_MS, what);
    close(n);
    close(c);
    close(s);
}

int main(void) {
    signal(SIGALRM, on_alarm);
    listener_shutdown(SHUT_RDWR, "SHUT_RDWR");
    listener_shutdown(SHUT_RD, "SHUT_RD");
    listener_shut_wr();
    unix_listener_shutdown();
    connected_shut_rd(0);
    connected_shut_rd(1);
    printf("accept-shutdown: %d failure(s)\n", failures);
    return failures != 0;
}
