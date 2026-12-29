// sigtimedwait fails with EINVAL for a timeout out of range (negative
// seconds or nanoseconds, or nanoseconds of a second or more), as on Linux,
// before it waits or takes a signal. iSH took the timeout as given: a
// negative one returned EAGAIN at once, and one with too many nanoseconds
// waited for them.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures;

static void bad(const char *what, long sec, long nsec) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    struct timespec ts = {sec, nsec};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    errno = 0;
    int r = sigtimedwait(&set, NULL, &ts);
    int e = errno;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    int ok = r == -1 && e == EINVAL && ms < 500;
    printf("  %s  %s: %d (%s) after %ld ms\n", ok ? "PASS" : "FAIL", what, r, strerror(e), ms);
    if (!ok)
        failures++;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    bad("negative seconds", -1, 0);
    bad("negative nanoseconds", 0, -1);
    bad("a second of nanoseconds", 0, 1000000000);
    // With the signal pending too: still EINVAL, and the signal stays.
    raise(SIGUSR1);
    bad("negative seconds, signal pending", -5, 0);
    sigset_t pending;
    sigpending(&pending);
    int kept = sigismember(&pending, SIGUSR1);
    printf("  %s  the pending signal stays pending\n", kept ? "PASS" : "FAIL");
    failures += !kept;
    struct timespec zero = {0, 0};
    int r = sigtimedwait(&set, NULL, &zero);
    printf("  %s  a zero timeout takes it: %d\n", r == SIGUSR1 ? "PASS" : "FAIL", r);
    failures += r != SIGUSR1;
    printf("sigtimedwait-inval: %d failure(s)\n", failures);
    return failures != 0;
}
