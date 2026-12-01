// Short-lived threads created and joined in a tight loop while other threads
// spin in user code, then the process exits with the spinners still running.
// Creating and ending a thread maps and unmaps its stack, which needs the
// address space's write lock; a spinner that never ends its time slice keeps
// the read lock and holds every such call up. Two kinds of spinner: a plain
// branch loop and a loop of calls that only return.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static atomic_int started;
static volatile unsigned long sink;

static void *branch_spinner(void *arg) {
    (void) arg;
    atomic_fetch_add(&started, 1);
    for (unsigned long i = 0;; i++)
        sink = i;
    return NULL;
}

__attribute__((noinline)) static unsigned long leaf(unsigned long x) {
    __asm__ volatile("" ::: "memory");
    return x + 1;
}

static void *call_spinner(void *arg) {
    (void) arg;
    atomic_fetch_add(&started, 1);
    unsigned long x = 0;
    for (;;)
        x = leaf(x);
    return NULL;
}

static void *short_lived(void *arg) {
    return arg;
}

static void *exits_itself(void *arg) {
    pthread_exit(arg);
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// thread-churn [spinners] [threads]
int main(int argc, char **argv) {
    int spinners = argc > 1 ? atoi(argv[1]) : 4;
    int threads = argc > 2 ? atoi(argv[2]) : 1000;
    pthread_attr_t detached;
    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    for (int i = 0; i < spinners; i++) {
        pthread_t t;
        if (pthread_create(&t, &detached, i % 2 ? call_spinner : branch_spinner, NULL) != 0) {
            printf("thread-churn: spinner %d not created\n", i);
            return 1;
        }
    }
    while (atomic_load(&started) < spinners)
        sched_yield();
    double start = now();
    int failures = 0;
    for (int i = 0; i < threads; i++) {
        pthread_t t;
        void *ret = NULL;
        if (pthread_create(&t, NULL, i % 3 ? short_lived : exits_itself, (void *) (long) (i + 1)) != 0 ||
                pthread_join(t, &ret) != 0 || ret != (void *) (long) (i + 1))
            failures++;
    }
    double took = now() - start;
    // Seconds go to stderr: the run script compares stdout with the native run.
    fprintf(stderr, "thread-churn: %d threads in %.2f s\n", threads, took);
    printf("thread-churn: %d spinners, %d threads, %d failure(s)\n", spinners, threads, failures);
    fflush(stdout);
    // Leave with the spinners still running: exit_group must stop them.
    exit(failures ? 1 : 0);
}
