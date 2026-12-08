// The values setitimer, timer_settime and timerfd_settime take, as on
// Linux: a negative time or microseconds (nanoseconds) out of range is
// EINVAL; a zero value disarms the timer, with TIMER_ABSTIME too; an
// absolute time gone by fires at once. iSH took a million microseconds and
// more as that many thousands of nanoseconds, and an absolute zero as a
// time gone by, so the timer fired instead of stopping.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int setitimer_value(long sec, long usec) {
    struct itimerval v = {.it_value = {.tv_sec = sec, .tv_usec = usec}};
    errno = 0;
    return setitimer(ITIMER_REAL, &v, NULL) == 0 ? 0 : errno;
}

static int setitimer_interval(long usec) {
    struct itimerval v = {.it_value = {.tv_sec = 100}, .it_interval = {.tv_usec = usec}};
    errno = 0;
    return setitimer(ITIMER_REAL, &v, NULL) == 0 ? 0 : errno;
}

static int sigalrm_within_ms(int ms) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    return sigtimedwait(&set, NULL, &t) == SIGALRM;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_BLOCK, &alrm, NULL);

    // setitimer
    check(setitimer_value(0, 1000000) == EINVAL, "setitimer: 1000000 us is EINVAL");
    check(setitimer_value(0, -1) == EINVAL, "setitimer: -1 us is EINVAL");
    check(setitimer_value(-1, 0) == EINVAL, "setitimer: -1 s is EINVAL");
    check(setitimer_interval(1000000) == EINVAL, "setitimer: an interval of 1000000 us is EINVAL");
    struct itimerval now;
    getitimer(ITIMER_REAL, &now);
    check(now.it_value.tv_sec == 0 && now.it_value.tv_usec == 0, "setitimer: and nothing refused armed it");
    check(setitimer_value(0, 999999) == 0, "setitimer: 999999 us is taken");
    getitimer(ITIMER_REAL, &now);
    check(now.it_value.tv_sec == 0 && now.it_value.tv_usec > 900000, "setitimer: and it is 999999 us");
    setitimer_value(0, 0);

    // timerfd_settime
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec spec = {.it_value = {.tv_sec = 0, .tv_nsec = 1000000000}};
    errno = 0;
    check(timerfd_settime(tfd, 0, &spec, NULL) == -1 && errno == EINVAL,
            "timerfd: 1000000000 ns is EINVAL");
    spec = (struct itimerspec) {.it_value = {.tv_sec = -1}};
    errno = 0;
    check(timerfd_settime(tfd, TFD_TIMER_ABSTIME, &spec, NULL) == -1 && errno == EINVAL,
            "timerfd: an absolute -1 s is EINVAL");
    spec = (struct itimerspec) {.it_value = {.tv_sec = 1}};
    timerfd_settime(tfd, 0, &spec, NULL);
    spec = (struct itimerspec) {{0, 0}, {0, 0}};
    check(timerfd_settime(tfd, TFD_TIMER_ABSTIME, &spec, NULL) == 0, "timerfd: an absolute zero is taken");
    struct itimerspec cur;
    timerfd_gettime(tfd, &cur);
    check(cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec == 0, "timerfd: and disarms the timer");
    usleep(50000);
    uint64_t n = 0;
    errno = 0;
    check(read(tfd, &n, sizeof(n)) == -1 && errno == EAGAIN, "timerfd: which does not fire");
    spec = (struct itimerspec) {.it_value = {.tv_sec = 1}};
    timerfd_settime(tfd, TFD_TIMER_ABSTIME, &spec, NULL);
    usleep(50000);
    n = 0;
    check(read(tfd, &n, sizeof(n)) == sizeof(n) && n == 1, "timerfd: an absolute time gone by fires at once");
    close(tfd);

    // timer_settime
    timer_t timer;
    struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == 0) {
        spec = (struct itimerspec) {.it_value = {.tv_nsec = -1}};
        errno = 0;
        check(timer_settime(timer, 0, &spec, NULL) == -1 && errno == EINVAL, "timer: -1 ns is EINVAL");
        spec = (struct itimerspec) {.it_value = {.tv_sec = 1}};
        timer_settime(timer, 0, &spec, NULL);
        spec = (struct itimerspec) {{0, 0}, {0, 0}};
        timer_settime(timer, TIMER_ABSTIME, &spec, NULL);
        timer_gettime(timer, &cur);
        check(cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec == 0, "timer: an absolute zero disarms");
        check(!sigalrm_within_ms(100), "timer: which sends no signal");
        spec = (struct itimerspec) {.it_value = {.tv_sec = 1}};
        timer_settime(timer, TIMER_ABSTIME, &spec, NULL);
        check(sigalrm_within_ms(1000), "timer: an absolute time gone by fires at once");
        timer_delete(timer);
    }

    printf("timer-values: %d failure(s)\n", failures);
    return failures != 0;
}
