// System V IPC waits on the Linux build: a semtimedop timeout lasts its
// time, and a blocked msgrcv sleeps. Their conditions had the wall clock
// while the waits measured on the monotonic one, so a timed wait ended at
// once (EAGAIN) and an untimed one spun on a CPU.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double clock_s(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int msqid;
static void *send_later(void *arg) {
    (void) arg;
    struct timespec ts = {1, 0};
    nanosleep(&ts, NULL);
    struct { long type; char text[4]; } msg = {1, "hi"};
    msgsnd(msqid, &msg, sizeof(msg.text), 0);
    return NULL;
}

int main(void) {
    alarm(30);
    setvbuf(stdout, NULL, _IONBF, 0);
    char what[120];

    int semid = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
    struct sembuf take = {0, -1, 0};
    struct timespec timeout = {1, 0};
    double start = clock_s(CLOCK_MONOTONIC);
    errno = 0;
    int r = semtimedop(semid, &take, 1, &timeout);
    double took = clock_s(CLOCK_MONOTONIC) - start;
    snprintf(what, sizeof(what), "semtimedop with a 1 s timeout waits 1 s (%.2f s)", took);
    check(r < 0 && errno == EAGAIN && took >= 0.9 && took < 2.0, what);
    semctl(semid, 0, IPC_RMID);

    msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    pthread_t thread;
    pthread_create(&thread, NULL, send_later, NULL);
    struct { long type; char text[4]; } msg;
    double cpu = clock_s(CLOCK_PROCESS_CPUTIME_ID);
    start = clock_s(CLOCK_MONOTONIC);
    ssize_t n = msgrcv(msqid, &msg, sizeof(msg.text), 0, 0);
    took = clock_s(CLOCK_MONOTONIC) - start;
    cpu = clock_s(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    pthread_join(thread, NULL);
    snprintf(what, sizeof(what), "msgrcv waits for the message sent after 1 s (%.2f s)", took);
    check(n == sizeof(msg.text) && strcmp(msg.text, "hi") == 0 && took >= 0.9, what);
    snprintf(what, sizeof(what), "and sleeps meanwhile (%.2f s of CPU time)", cpu);
    check(cpu < 0.3, what);
    msgctl(msqid, IPC_RMID, NULL);

    printf("ipc-wait: %d failure(s)\n", failures);
    return failures != 0;
}
