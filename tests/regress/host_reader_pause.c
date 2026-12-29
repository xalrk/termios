// Host-linked: a reader that comes back between guest quanta while a writer
// retries for mem->lock waits about a millisecond, however long each of its
// short pauses takes. The pauses are stretched here with a large timer slack,
// as a host that coalesces timers stretches them; a bound on the number of
// pauses then held every quantum up for tens of milliseconds.
#define _GNU_SOURCE
#include <stdio.h>
#include <sys/prctl.h>
#include <time.h>
#include "util/sync.h"

static double ms_since(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1e3 + (now.tv_nsec - start->tv_nsec) / 1e6;
}

// The shortest of several waits, so that a busy runner does not fail it.
static double shortest_wait(wrlock_t *lock) {
    double best = 1e9;
    for (int i = 0; i < 5; i++) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        read_wrlock_behind_writer(lock);
        double ms = ms_since(&start);
        read_wrunlock(lock);
        if (ms < best)
            best = ms;
    }
    return best;
}

int main(void) {
    // 0.5 ms of slack on every sleep of this thread.
    if (prctl(PR_SET_TIMERSLACK, 500000UL, 0, 0, 0) != 0) {
        perror("prctl");
        return 1;
    }
    wrlock_t lock;
    wrlock_init(&lock);
    int failures = 0;

    double idle = shortest_wait(&lock);
    printf("no writer: %.3f ms\n", idle);
    if (idle > 0.5) {
        printf("FAIL: a reader waited with no writer retrying\n");
        failures++;
    }

    // A writer that keeps retrying and never wins.
    atomic_store(&lock.writers, 1);
    double behind = shortest_wait(&lock);
    atomic_store(&lock.writers, 0);
    printf("writer retrying: %.3f ms\n", behind);
    if (behind < 0.9) {
        printf("FAIL: the reader did not give the writer its chance\n");
        failures++;
    }
    if (behind > 8.0) {
        printf("FAIL: the reader waited %.3f ms behind a writer\n", behind);
        failures++;
    }

    wrlock_destroy(&lock);
    if (failures != 0)
        return 1;
    printf("reader-pause-ok\n");
    return 0;
}
