// A signal sent to a process goes to a thread that does not block it. iSH
// always delivered to the thread-group leader, so with the main thread
// blocking a signal that another thread handles or sigwaits for (the usual
// signal-handling-thread pattern) nothing ever happened. A signal sent to a
// thread with tgkill stays with that thread.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void on_alarm(int sig) {
    (void) sig;
    static const char msg[] = "HUNG\n";
    write(1, msg, sizeof msg - 1);
    _exit(1);
}

static pid_t gettid_(void) { return (pid_t) syscall(SYS_gettid); }

static volatile pid_t handled_by;
static void on_usr1(int sig) { (void) sig; handled_by = gettid_(); }

static volatile int stop;
static volatile pid_t helper_tid;

static void *handler_thread(void *arg) {
    (void) arg;
    helper_tid = gettid_();
    while (!stop) {
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static volatile int waited_sig;
static void *sigwait_thread(void *arg) {
    sigset_t *set = arg;
    helper_tid = gettid_();
    int sig = 0;
    if (sigwait(set, &sig) == 0)
        waited_sig = sig;
    return NULL;
}

static void wait_for(volatile pid_t *v) {
    for (int i = 0; i < 400 && *v == 0; i++) {
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

int main(void) {
    signal(SIGALRM, on_alarm);
    alarm(20);
    struct sigaction sa = { .sa_handler = on_usr1 };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);

    puts("kill() with the main thread blocking the signal");
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_t t;
    pthread_create(&t, NULL, handler_thread, NULL);
    wait_for(&helper_tid);
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);
    kill(getpid(), SIGUSR1);
    wait_for(&handled_by);
    check(handled_by == helper_tid, "the handler ran on the thread that does not block it");
    stop = 1;
    pthread_join(t, NULL);
    sigset_t pending;
    sigpending(&pending);
    check(!sigismember(&pending, SIGUSR1), "nothing left pending on the main thread");

    puts("tgkill() to the main thread stays with it");
    handled_by = 0;
    helper_tid = 0;
    stop = 0;
    pthread_create(&t, NULL, handler_thread, NULL);
    wait_for(&helper_tid);
    syscall(SYS_tgkill, getpid(), gettid_(), SIGUSR1);
    struct timespec ts = {0, 100 * 1000 * 1000};
    nanosleep(&ts, NULL);
    check(handled_by == 0, "no other thread ran the handler");
    sigpending(&pending);
    check(sigismember(&pending, SIGUSR1), "pending on the main thread");
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
    check(handled_by == gettid_(), "and handled there once unblocked");
    stop = 1;
    pthread_join(t, NULL);

    puts("a thread that sigwaits for a signal every thread blocks");
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, NULL);
    helper_tid = 0;
    pthread_create(&t, NULL, sigwait_thread, &usr2);
    wait_for(&helper_tid);
    ts.tv_nsec = 200 * 1000 * 1000;
    nanosleep(&ts, NULL);
    kill(getpid(), SIGUSR2);
    pthread_join(t, NULL);
    check(waited_sig == SIGUSR2, "sigwait returned the signal");

    printf("signal-thread: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
