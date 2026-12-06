// A socket wait with SO_RCVTIMEO set ends with EINTR when a signal handler
// runs, even one installed with SA_RESTART, as on Linux: restarting it would
// start its timeout over, and a periodic signal (Go's preemption signal)
// would keep the timeout from ever expiring. Without a timeout the wait is
// still restarted after the handler. SO_RCVTIMEO itself: iSH knew only the
// number 32-bit programs use (66), and refused arm64 programs' (20).
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static volatile sig_atomic_t ticks;
static int wake_fd = -1;     // written to after a few ticks, when set
static void on_alarm(int sig) {
    (void) sig;
    ticks++;
    if (wake_fd >= 0 && ticks == 3) {
        char c = 'x';
        if (write(wake_fd, &c, 1) != 1) {}
    }
    if (ticks >= 30) {
        // Stop ticking, so that a restarted wait ends by its timeout.
        struct itimerval off = {{0, 0}, {0, 0}};
        setitimer(ITIMER_REAL, &off, NULL);
    }
}

static void start_ticks(void) {
    ticks = 0;
    struct itimerval every = {{0, 100000}, {0, 100000}};
    setitimer(ITIMER_REAL, &every, NULL);
}

static void stop_ticks(void) {
    struct itimerval off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &off, NULL);
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(60);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);

    char buf[4];
    for (int use_read = 0; use_read < 2; use_read++) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
            perror("socketpair");
            return 1;
        }
        struct timeval timeout = {1, 0}, back = {0, 0};
        socklen_t back_len = sizeof(back);
        int set = setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        int got = getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &back, &back_len);
        if (!use_read)
            check(set == 0 && got == 0 && back.tv_sec == 1 && back.tv_usec == 0,
                "setsockopt and getsockopt SO_RCVTIMEO (the number 64-bit programs use)");
        long start = now_ms();
        start_ticks();
        ssize_t n = use_read ? read(sv[0], buf, 1) : recv(sv[0], buf, 1, 0);
        int saved = errno;
        long took = now_ms() - start;
        stop_ticks();
        char what[160];
        snprintf(what, sizeof(what), "%s with SO_RCVTIMEO and an SA_RESTART handler: EINTR (got %zd, %s, after %ld ms)",
            use_read ? "read" : "recv", n, n < 0 ? strerror(saved) : "data", took);
        check(n < 0 && saved == EINTR && took < 900, what);
        close(sv[0]);
        close(sv[1]);
    }

    // No timeout: the handler runs and the wait goes on until data comes.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 1;
    }
    wake_fd = sv[1];
    start_ticks();
    ssize_t n = recv(sv[0], buf, 1, 0);
    int saved = errno;
    stop_ticks();
    wake_fd = -1;
    char what[160];
    snprintf(what, sizeof(what), "recv without a timeout is restarted after the handler (got %zd, %s, %d tick(s))",
        n, n < 0 ? strerror(saved) : "data", (int) ticks);
    check(n == 1 && ticks >= 3, what);

    printf("sock-timeout-eintr: %d failure(s)\n", failures);
    return failures != 0;
}
