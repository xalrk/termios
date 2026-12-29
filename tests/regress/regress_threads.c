// Threads start under every libc. glibc creates threads with clone3 and
// gives up when it fails with anything but ENOSYS; iSH refused the pidfd
// word glibc always fills in, so no glibc program could start a thread.
// Built as a static musl, a static glibc and a dynamic glibc binary.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define THREADS 8
#define ROUNDS 20000

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static long counter;
static pid_t tids[THREADS];

static void *worker(void *arg) {
    int i = (int) (long) arg;
    tids[i] = (pid_t) syscall(SYS_gettid);
    for (int r = 0; r < ROUNDS; r++) {
        pthread_mutex_lock(&mutex);
        counter++;
        pthread_mutex_unlock(&mutex);
    }
    return (void *) (long) (i + 1);
}

int main(void) {
    int failures = 0;
    pthread_t t[THREADS];
    int started = 0;
    for (int i = 0; i < THREADS; i++) {
        int err = pthread_create(&t[i], NULL, worker, (void *) (long) i);
        if (err != 0) {
            printf("  FAIL  pthread_create %d: %s\n", i, strerror(err));
            failures++;
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++) {
        void *ret = NULL;
        if (pthread_join(t[i], &ret) != 0 || ret != (void *) (long) (i + 1))
            failures++;
    }
    if (counter != (long) started * ROUNDS)
        failures++;
    int distinct = 1;
    for (int i = 0; i < started; i++)
        for (int j = 0; j < i; j++)
            if (tids[i] == tids[j] || tids[i] == getpid())
                distinct = 0;
    if (!distinct)
        failures++;
    printf("  %s  %d threads started, joined and counted %ld\n", failures ? "FAIL" : "PASS", started, counter);
    printf("threads: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
