// A process queues at most 65536 real-time signals even when guest root
// raises RLIMIT_SIGPENDING to infinity: each one is host memory. Past that,
// sigqueue fails with EAGAIN. iSH queued them without bound. With that many
// queued, a system call stays fast: iSH walked the whole queue on the way out
// of each one.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void) {
    alarm(120);
    struct rlimit rl = {RLIM_INFINITY, RLIM_INFINITY};
    if (setrlimit(RLIMIT_SIGPENDING, &rl) < 0) {
        printf("setrlimit: %s\n", strerror(errno));
        return 1;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &set, NULL);
    union sigval v = {0};
    long queued = 0;
    int err = 0;
    while (queued < 200000) {
        if (sigqueue(getpid(), SIGRTMIN, v) < 0) {
            err = errno;
            break;
        }
        queued++;
    }
    int ok = queued == 65536 && err == EAGAIN;
    printf("  %s  queued %ld before %s\n", ok ? "PASS" : "FAIL", queued, err ? strerror(err) : "stopping");
    double start = now_s();
    for (int i = 0; i < 10000; i++)
        getppid();
    double took = now_s() - start;
    int fast = took < 1.0;
    printf("  %s  10000 system calls with them queued take %.3f s\n", fast ? "PASS" : "FAIL", took);
    // Take a few back, so the queue is known to work after the refusal.
    struct timespec zero = {0, 0};
    int taken = 0;
    while (taken < 10 && sigtimedwait(&set, NULL, &zero) == SIGRTMIN)
        taken++;
    int ok2 = taken == 10 && sigqueue(getpid(), SIGRTMIN, v) == 0;
    printf("  %s  after taking some, one more queues\n", ok2 ? "PASS" : "FAIL");
    int failures = !ok + !ok2 + !fast;
    printf("rt-queue-ceiling: %d failure(s)\n", failures);
    return failures != 0;
}
