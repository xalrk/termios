// ppoll waits for the whole timespec: a timeout under a millisecond waits
// that long instead of returning at once (iSH cut it to whole milliseconds,
// so callers that wait in a loop spun), and a long one is not cut short by
// an overflow. A bad timespec is EINVAL. select counts every ready bit.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void on_usr1(int sig) {
    (void) sig;
}

static pthread_t main_thread;
static void *poke_later(void *arg) {
    (void) arg;
    struct timespec ts = {1, 500000000};
    nanosleep(&ts, NULL);
    pthread_kill(main_thread, SIGUSR1);
    return NULL;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    int p[2];
    if (pipe(p) != 0)
        return 2;
    struct pollfd fd = {.fd = p[0], .events = POLLIN};

    // 200 waits of 500 microseconds on a pipe with nothing in it.
    double start = now();
    int zeros = 0;
    for (int i = 0; i < 200; i++) {
        struct timespec ts = {0, 500000};
        if (ppoll(&fd, 1, &ts, NULL) == 0)
            zeros++;
    }
    double took = now() - start;
    printf("    200 ppoll waits of 500 us took %.1f ms\n", took * 1000);
    check(zeros == 200, "each times out with 0");
    check(took >= 0.095, "together they wait at least 100 ms");

    // 1.7 ms: at least 1.7 ms, not 1.
    start = now();
    for (int i = 0; i < 50; i++) {
        struct timespec ts = {0, 1700000};
        ppoll(&fd, 1, &ts, NULL);
    }
    took = now() - start;
    printf("    50 ppoll waits of 1.7 ms took %.1f ms\n", took * 1000);
    check(took >= 0.084, "a 1.7 ms wait is not cut to 1 ms");

    // 4294968 s is more milliseconds than an int holds: it waits until a
    // signal (sent after 1.5 s) rather than for the 0.7 s it wrapped to.
    struct sigaction sa = {.sa_handler = on_usr1};
    sigaction(SIGUSR1, &sa, NULL);
    main_thread = pthread_self();
    pthread_t t;
    pthread_create(&t, NULL, poke_later, NULL);
    start = now();
    struct timespec long_ts = {4294968, 0};
    int r = ppoll(&fd, 1, &long_ts, NULL);
    int e = errno;
    took = now() - start;
    pthread_join(t, NULL);
    printf("    ppoll for 4294968 s: %d (errno %d) after %.2f s\n", r, e, took);
    check(r < 0 && e == EINTR && took > 1.3, "a timeout of 4294968 s waits until the signal");

    struct timespec bad = {0, 1000000000};
    errno = 0;
    check(ppoll(&fd, 1, &bad, NULL) < 0 && errno == EINVAL, "ppoll with tv_nsec of 1e9: EINVAL");
    struct timespec negative = {-1, 0};
    errno = 0;
    check(ppoll(&fd, 1, &negative, NULL) < 0 && errno == EINVAL, "ppoll with a negative tv_sec: EINVAL");

    // A socket with data to read and room to write is two ready bits.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return 2;
    if (write(sv[1], "x", 1) != 1)
        return 2;
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_SET(sv[0], &rd);
    FD_SET(sv[0], &wr);
    FD_SET(p[0], &rd);
    struct timeval tv = {0, 0};
    int n = select(sv[0] > p[0] ? sv[0] + 1 : p[0] + 1, &rd, &wr, NULL, &tv);
    printf("    select: %d\n", n);
    check(n == 2 && FD_ISSET(sv[0], &rd) && FD_ISSET(sv[0], &wr) && !FD_ISSET(p[0], &rd),
            "select counts a socket ready to read and to write twice");

    printf("ppoll-timeout: %d failure(s)\n", failures);
    return failures != 0;
}
