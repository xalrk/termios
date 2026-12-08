// A signal sent just as a thread goes to sleep in a kernel wait (here a
// read of an empty eventfd) wakes it. iSH looked for a pending signal and
// only then said which condition it would sleep on, so a signal sent in
// between found no sleeper to wake: the thread slept on with the signal
// pending. One thread reads in a loop, another signals it each time the
// previous signal has been handled (after a varying pause); each signal must
// be handled within 2 s.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 10000

static int efd;
static volatile pid_t reader_tid;
static volatile int handled, stop;

static void on_usr2(int sig) {
    (void) sig;
    __atomic_add_fetch(&handled, 1, __ATOMIC_SEQ_CST);
}

static void *reader(void *arg) {
    (void) arg;
    reader_tid = (pid_t) syscall(SYS_gettid);
    uint64_t v;
    while (!stop) {
        if (read(efd, &v, sizeof(v)) < 0 && errno != EINTR)
            break;
    }
    return NULL;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void) {
    alarm(120);
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa = {.sa_handler = on_usr2}; // no SA_RESTART
    sigaction(SIGUSR2, &sa, NULL);
    efd = eventfd(0, 0);
    if (efd < 0)
        return 2;
    pthread_t t;
    pthread_create(&t, NULL, reader, NULL);
    while (reader_tid == 0)
        sched_yield();

    int stalls = 0;
    double worst = 0;
    for (int i = 0; i < ROUNDS && stalls == 0; i++) {
        int before = handled;
        // A varying pause first, so that over the rounds the signal lands
        // at every point of the reader's way back into its wait.
        for (volatile unsigned spin = (unsigned) (i * 2654435761u) % 4096; spin > 0; spin--) {}
        double start = now();
        syscall(SYS_tgkill, getpid(), reader_tid, SIGUSR2);
        while (handled == before && now() - start < 2.0) {}
        double took = now() - start;
        if (took > worst)
            worst = took;
        if (handled == before)
            stalls++;
    }
    stop = 1;
    uint64_t one = 1;
    if (write(efd, &one, sizeof(one)) != sizeof(one))
        return 2;
    pthread_join(t, NULL);
    printf("    %d signals, slowest handled after %.1f ms\n", handled, worst * 1000);
    printf("  %s  every signal to a thread going to sleep in a read wakes it\n", stalls ? "FAIL" : "PASS");
    printf("wait-signal-race: %d failure(s)\n", stalls);
    return stalls != 0;
}
