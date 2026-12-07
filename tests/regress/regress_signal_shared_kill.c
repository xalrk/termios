// Stop, continue and kill of a process with several threads that block every
// signal, two of them waiting in sigwaitinfo for all of them (the full set,
// which includes SIGKILL and SIGSTOP), as on Linux: SIGSTOP stops it and is
// never taken by sigwaitinfo, the signals sent after SIGCONT are taken by
// the waiting threads, and SIGKILL ends the process however it waits.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static int report;

// Takes every signal sent and reports its number.
static void *wait_all(void *arg) {
    (void) arg;
    sigset_t all;
    sigfillset(&all);
    for (;;) {
        int sig = sigwaitinfo(&all, NULL);
        if (sig > 0 && write(report, &sig, sizeof sig) != sizeof sig)
            _exit(3);
    }
    return NULL;
}

static void *sleep_forever(void *arg) {
    (void) arg;
    for (;;) {
        struct timespec ts = {0, 10 * 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void child(void) {
    sigset_t all;
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, NULL);
    pthread_t t;
    pthread_create(&t, NULL, wait_all, NULL);
    pthread_create(&t, NULL, sleep_forever, NULL);
    int ready = 0;
    if (write(report, &ready, sizeof ready) != sizeof ready)
        _exit(3);
    wait_all(NULL);
}

// The next signal number the child reports, or -1 after 10 s.
static int next_report(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    if (poll(&p, 1, 10000) != 1)
        return -1;
    int sig;
    return read(fd, &sig, sizeof sig) == sizeof sig ? sig : -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(60);
    int p[2];
    if (pipe(p) != 0)
        check(0, "pipe");
    report = p[1];
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        child();
        _exit(0);
    }
    close(p[1]);
    check(next_report(p[0]) == 0, "the child runs, its threads waiting for every signal");
    struct timespec settle = {0, 200 * 1000000};
    nanosleep(&settle, NULL);

    kill(pid, SIGSTOP);
    int status = 0;
    check(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
          "SIGSTOP stops it");
    kill(pid, SIGCONT);
    kill(pid, SIGTERM);
    int first = next_report(p[0]), second = next_report(p[0]);
    check((first == SIGCONT && second == SIGTERM) || (first == SIGTERM && second == SIGCONT),
          "after SIGCONT, its waiting threads take SIGCONT and SIGTERM, and never SIGSTOP");

    kill(pid, SIGUSR1);
    check(next_report(p[0]) == SIGUSR1, "and a signal sent later");

    kill(pid, SIGKILL);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    check(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "SIGKILL ends it although every thread waits for every signal");
    clock_gettime(CLOCK_MONOTONIC, &end);
    long ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    check(ms < 1400, "at once (before the exit safety valve's 1.5 s)");
    close(p[0]);
    printf("signal-shared-kill: %d failure(s)\n", failures);
    return failures != 0;
}
