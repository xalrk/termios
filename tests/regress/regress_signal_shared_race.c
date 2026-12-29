// A signal sent to the process just as a thread that is not the main one
// starts to wait for it, 300 times from another thread and 300 times from
// another process, every thread blocking it: each is taken exactly once,
// none is lost, none arrives twice, and nothing hangs (each wait gives up
// after 10 s and counts as lost). From another process the signal is a
// real-time one sent with sigqueue(), whose value names the round.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 300

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static sigset_t one(int sig) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    return set;
}

// The waiting thread writes a byte to `ready` just before each wait; the
// sender sends one signal per byte it reads.
struct waiter {
    int sig;
    int ready;
    int taken, lost, wrong;
};

static void *wait_rounds(void *arg) {
    struct waiter *w = arg;
    sigset_t set = one(w->sig);
    for (int round = 0; round < ROUNDS; round++) {
        if (write(w->ready, "r", 1) != 1)
            break;
        siginfo_t info;
        struct timespec limit = {10, 0};
        int sig = sigtimedwait(&set, &info, &limit);
        if (sig == w->sig) {
            w->taken++;
            // From the other process, the value is the round.
            if (w->sig != SIGUSR1 && info.si_value.sival_int != round)
                w->wrong++;
        } else {
            w->lost++;
        }
    }
    return NULL;
}

static void *send_rounds(void *arg) {
    int ready = *(int *) arg;
    char byte;
    for (int round = 0; round < ROUNDS; round++) {
        if (read(ready, &byte, 1) != 1)
            break;
        kill(getpid(), SIGUSR1);
    }
    return NULL;
}

static int left_over(int sig) {
    sigset_t set = one(sig);
    struct timespec now = {0, 0};
    int n = 0;
    while (sigtimedwait(&set, NULL, &now) == sig)
        n++;
    return n;
}

static void from_thread(void) {
    int p[2];
    if (pipe(p) != 0)
        check(0, "pipe");
    struct waiter w = {.sig = SIGUSR1, .ready = p[1]};
    pthread_t waiter, sender;
    pthread_create(&waiter, NULL, wait_rounds, &w);
    pthread_create(&sender, NULL, send_rounds, &p[0]);
    pthread_join(waiter, NULL);
    close(p[1]);
    pthread_join(sender, NULL);
    close(p[0]);
    check(w.taken == ROUNDS && w.lost == 0, "from another thread: every signal taken, none lost");
    check(left_over(SIGUSR1) == 0, "from another thread: none left over (no duplicate)");
}

static void from_process(void) {
    int sig = SIGRTMIN + 4;
    int p[2];
    if (pipe(p) != 0)
        check(0, "pipe");
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        close(p[1]);
        char byte;
        for (int round = 0; round < ROUNDS; round++) {
            if (read(p[0], &byte, 1) != 1)
                _exit(1);
            union sigval value = {.sival_int = round};
            if (sigqueue(parent, sig, value) != 0)
                _exit(2);
        }
        _exit(0);
    }
    close(p[0]);
    struct waiter w = {.sig = sig, .ready = p[1]};
    pthread_t waiter;
    pthread_create(&waiter, NULL, wait_rounds, &w);
    pthread_join(waiter, NULL);
    close(p[1]);
    int status = 0;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "from another process: every sigqueue() succeeded");
    check(w.taken == ROUNDS && w.lost == 0, "from another process: every signal taken, none lost");
    check(w.wrong == 0, "from another process: each in its round (none twice, none out of order)");
    check(left_over(sig) == 0, "from another process: none left over");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(120);
    // Every thread blocks the signals: the threads inherit the mask.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGRTMIN + 4);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    from_thread();
    from_process();
    printf("signal-shared-race: %d failure(s)\n", failures);
    return failures != 0;
}
