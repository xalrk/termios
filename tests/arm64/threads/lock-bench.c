// Lock-heavy microbenchmark for the interpreter's atomic paths: uncontended
// and contended pthread mutexes and atomic increments. Prints the time per
// operation; asserts only that the counts add up (no timing check).
//   lock-bench [ITERATIONS]
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define THREADS 4
static long iterations = 200000;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t counter, atomic_counter;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *mutex_loop(void *arg) {
    (void) arg;
    for (long i = 0; i < iterations; i++) {
        pthread_mutex_lock(&mutex);
        counter++;
        pthread_mutex_unlock(&mutex);
    }
    return NULL;
}

static void *atomic_loop(void *arg) {
    (void) arg;
    for (long i = 0; i < iterations; i++)
        __atomic_fetch_add(&atomic_counter, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static double run(void *(*fn)(void *), int threads) {
    pthread_t t[THREADS];
    double start = now();
    for (int i = 0; i < threads; i++)
        pthread_create(&t[i], NULL, fn, NULL);
    for (int i = 0; i < threads; i++)
        pthread_join(t[i], NULL);
    return (now() - start) * 1e9 / ((double) iterations * threads);
}

int main(int argc, char **argv) {
    if (argc > 1)
        iterations = atol(argv[1]);
    double m1 = run(mutex_loop, 1), mN = run(mutex_loop, THREADS);
    double a1 = run(atomic_loop, 1), aN = run(atomic_loop, THREADS);
    printf("lock-bench mutex uncontended %.1f ns/op, contended (%d threads) %.1f ns/op\n", m1, THREADS, mN);
    printf("lock-bench atomic uncontended %.1f ns/op, contended (%d threads) %.1f ns/op\n", a1, THREADS, aN);
    uint64_t want = (uint64_t) iterations * (1 + THREADS);
    if (counter != want || atomic_counter != want) {
        printf("lock-bench-failed counts %llu %llu, want %llu\n", (unsigned long long) counter,
               (unsigned long long) atomic_counter, (unsigned long long) want);
        return 1;
    }
    printf("lock-bench-ok\n");
    return 0;
}
