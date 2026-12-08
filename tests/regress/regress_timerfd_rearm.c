// timerfd_settime while the timer fires, and a timer set again to an earlier
// time. iSH held the timerfd's lock around setting the timer while the
// timer's thread held the timer's lock to take the timerfd's: a timerfd set
// again as it fired deadlocked both. A timer's thread slept to its deadline
// in nanosleep, woken for a new time by a SIGUSR1 that it missed when the
// signal came just before the sleep began: the timer then fired at the old
// time. As on Linux, setting the timer drops the expirations not yet read.
//   regress_timerfd_rearm [deadlock|earlier|reset]  (all three by default)
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static int set(int fd, long long value_ns, long long interval_ns) {
    struct itimerspec it = {
        .it_value = {value_ns / 1000000000, value_ns % 1000000000},
        .it_interval = {interval_ns / 1000000000, interval_ns % 1000000000},
    };
    return timerfd_settime(fd, 0, &it, NULL);
}

static volatile int stop;
static void *reader(void *arg) {
    int fd = *(int *) arg;
    uint64_t n;
    while (!stop) {
        if (read(fd, &n, sizeof(n)) < 0 && errno != EAGAIN)
            break;
    }
    return NULL;
}

// The timer fires every microsecond while it is set again 20000 times,
// with a reader taking the expirations. A deadlock ends the run by alarm.
static void deadlock_case(void) {
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (fd < 0) {
        check(0, "timerfd_create");
        return;
    }
    pthread_t thread;
    stop = 0;
    pthread_create(&thread, NULL, reader, &fd);
    int bad = 0;
    for (int i = 0; i < 20000; i++) {
        if (set(fd, 1000, 1000) != 0)
            bad++;
    }
    stop = 1;
    set(fd, 0, 0);
    pthread_join(thread, NULL);
    close(fd);
    check(bad == 0, "deadlock: 20000 settime calls on a timer firing every microsecond return");
}

// Set far away, then soon after to 2 ms from now: the expiration comes in
// time, 1000 times, each on a new timer (a new timer thread), the second
// call 0 to 105 microseconds after the first.
static void earlier_case(void) {
    int late = 0, worst = 0;
    for (int i = 0; i < 1000; i++) {
        int fd = timerfd_create(CLOCK_MONOTONIC, 0);
        if (fd < 0) {
            check(0, "timerfd_create");
            return;
        }
        set(fd, 3600LL * 1000000000, 0);
        if (i % 8 != 0) {
            struct timespec pause = {0, (i % 8) * 15000};
            nanosleep(&pause, NULL);
        }
        long long start = now_ms();
        set(fd, 2000000, 0);
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int r = poll(&p, 1, 3000);
        int took = (int) (now_ms() - start);
        if (r != 1)
            late++;
        if (took > worst)
            worst = took;
        close(fd);
    }
    printf("    earlier: slowest expiration %d ms\n", worst);
    check(late == 0, "earlier: a timer set again to 2 ms fires within 3 s, 1000 times");
}

static void reset_case(void) {
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (fd < 0) {
        check(0, "timerfd_create");
        return;
    }
    set(fd, 1000000, 1000000);
    usleep(20000);
    uint64_t n = 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int fired = poll(&p, 1, 1000) == 1;
    set(fd, 3600LL * 1000000000, 0);
    ssize_t r = read(fd, &n, sizeof(n));
    int read_errno = r < 0 ? errno : 0;
    struct itimerspec cur;
    int got = timerfd_gettime(fd, &cur) == 0;
    close(fd);
    check(fired, "reset: the timer expired before it was set again");
    check(r < 0 && read_errno == EAGAIN, "reset: setting the timer drops the expirations not read");
    check(got && cur.it_value.tv_sec > 3500 && cur.it_interval.tv_sec == 0 &&
            cur.it_interval.tv_nsec == 0, "reset: timerfd_gettime gives the new time");
}

int main(int argc, char **argv) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *which = argc > 1 ? argv[1] : "all";
    if (!strcmp(which, "all") || !strcmp(which, "deadlock"))
        deadlock_case();
    if (!strcmp(which, "all") || !strcmp(which, "earlier"))
        earlier_case();
    if (!strcmp(which, "all") || !strcmp(which, "reset"))
        reset_case();
    printf("timerfd-rearm: %d failure(s)\n", failures);
    return failures != 0;
}
