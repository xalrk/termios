// semtimedop's timeout counts from the call, as on Linux: iSH started the
// whole timeout again at each wakeup, and every semop of another process
// wakes the waiters, so a waiter on a busy set never timed out. A timeout
// out of range is EINVAL.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int semid;
static volatile int stop;

// Changes semaphore 1 every 50 ms: each change wakes the waiters.
static void *busy(void *arg) {
    (void) arg;
    while (!stop) {
        struct sembuf op = {1, 1, 0};
        semop(semid, &op, 1);
        struct timespec ts = {0, 50 * 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int main(void) {
    alarm(30);
    setvbuf(stdout, NULL, _IONBF, 0);
    semid = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
    if (semid < 0) {
        printf("  FAIL  semget: %d\n", errno);
        return 1;
    }
    pthread_t thread;
    pthread_create(&thread, NULL, busy, NULL);

    // Semaphore 0 is 0: taking one waits until the timeout.
    struct sembuf take = {0, -1, 0};
    struct timespec timeout = {1, 0};
    double start = now_s();
    errno = 0;
    int r = semtimedop(semid, &take, 1, &timeout);
    double took = now_s() - start;
    char what[120];
    snprintf(what, sizeof(what), "a 1 s timeout ends after 1 s with EAGAIN while the set is busy (%.2f s, %s)",
             took, r < 0 ? strerror(errno) : "taken");
    check(r < 0 && errno == EAGAIN && took >= 0.9 && took < 2.0, what);
    stop = 1;
    pthread_join(thread, NULL);

    // A zero timeout does not wait.
    timeout = (struct timespec) {0, 0};
    errno = 0;
    r = semtimedop(semid, &take, 1, &timeout);
    check(r < 0 && errno == EAGAIN, "a zero timeout: EAGAIN at once");

    struct timespec bad[] = {{0, 1000000000}, {0, -1}, {-1, 0}};
    for (int i = 0; i < 3; i++) {
        errno = 0;
        r = semtimedop(semid, &take, 1, &bad[i]);
        snprintf(what, sizeof(what), "timeout {%ld, %ld}: EINVAL", (long) bad[i].tv_sec, bad[i].tv_nsec);
        check(r < 0 && errno == EINVAL, what);
    }

    semctl(semid, 0, IPC_RMID);
    printf("semtimedop-deadline: %d failure(s)\n", failures);
    return failures != 0;
}
