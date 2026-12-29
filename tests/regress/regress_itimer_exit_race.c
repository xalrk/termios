// A thread sets a one-shot ITIMER_REAL and ends just as it fires: the
// process must still get its SIGALRM. The timer signals the thread that
// set it, and was handed to another thread only after the ending thread
// had let go of its signal state, so a SIGALRM sent between the two was
// dropped. Each round a thread arms the timer and ends after a time close
// to it; the main thread then waits for the signal for up to a second. (The
// gap was a few microseconds wide: rounds seldom hit it.)
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static long spin_us;

static void *setter(void *arg) {
    (void) arg;
    struct itimerval v = {.it_value = {.tv_usec = 2000}};
    long long start = now_ns();
    setitimer(ITIMER_REAL, &v, NULL);
    while (now_ns() - start < spin_us * 1000LL)
        continue;
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_BLOCK, &alrm, NULL);
    enum { ROUNDS = 800 };
    int lost = 0;
    for (int round = 0; round < ROUNDS; round++) {
        // Ends from 1 ms to 2.6 ms after arming a 2 ms timer.
        spin_us = 1000 + (round * 7) % 1600;
        pthread_t t;
        pthread_create(&t, NULL, setter, NULL);
        pthread_join(t, NULL);
        struct timespec wait = {1, 0};
        if (sigtimedwait(&alrm, NULL, &wait) != SIGALRM) {
            printf("  FAIL  round %d (thread ended after %ld us): no SIGALRM\n", round, spin_us);
            if (++lost >= 3)
                break;
        }
    }
    printf("itimer-exit-race: %d failure(s)\n", lost);
    return lost != 0;
}
