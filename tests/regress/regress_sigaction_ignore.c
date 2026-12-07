// sigaction that makes a signal ignored (SIG_IGN, or SIG_DFL for a signal
// whose default is to ignore it) discards it where it is pending, also while
// it is blocked, in every thread of the process, as Linux does. A handler,
// or SIG_DFL for a signal whose default is not to ignore it, leaves it
// pending. The guest kept such a signal queued until it was unblocked, so
// sigpending, a signalfd and sigwait still saw it.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int failures;
static volatile sig_atomic_t handled;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static void handler(int sig) {
    (void) sig;
    handled++;
}

static void set_action(int sig, void (*how)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = how;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
}

static void block(int sig) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_BLOCK, &set, NULL);
}

static void unblock(int sig) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

static int pending_has(int sig) {
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, sig);
}

static pthread_barrier_t barrier;

static void *other_thread(void *arg) {
    int *seen = arg;
    pthread_barrier_wait(&barrier);  // SIGUSR1 was sent to this thread
    seen[0] = pending_has(SIGUSR1);
    pthread_barrier_wait(&barrier);  // checked; the main thread sets SIG_IGN
    pthread_barrier_wait(&barrier);  // the action is SIG_IGN now
    seen[1] = pending_has(SIGUSR1);
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(30);

    // SIG_IGN discards a pending, blocked signal.
    set_action(SIGUSR1, handler);
    block(SIGUSR1);
    raise(SIGUSR1);
    check(pending_has(SIGUSR1), "SIGUSR1 pending while blocked");
    set_action(SIGUSR1, SIG_IGN);
    check(!pending_has(SIGUSR1), "SIG_IGN discards the pending SIGUSR1");
    set_action(SIGUSR1, handler);
    unblock(SIGUSR1);
    check(handled == 0, "no handler runs after unblocking");

    // SIG_DFL for a signal ignored by default (SIGURG) discards it.
    set_action(SIGURG, handler);
    block(SIGURG);
    raise(SIGURG);
    check(pending_has(SIGURG), "SIGURG pending while blocked");
    set_action(SIGURG, SIG_DFL);
    check(!pending_has(SIGURG), "SIG_DFL discards the pending SIGURG");
    unblock(SIGURG);

    // A handler leaves it pending, and it runs once unblocked.
    set_action(SIGUSR2, SIG_IGN);
    block(SIGUSR2);
    raise(SIGUSR2);
    check(pending_has(SIGUSR2), "SIGUSR2 pending while blocked and ignored");
    set_action(SIGUSR2, handler);
    check(pending_has(SIGUSR2), "a handler leaves SIGUSR2 pending");
    unblock(SIGUSR2);
    check(handled == 1, "the handler runs once SIGUSR2 is unblocked");

    // SIG_DFL for a signal that terminates by default leaves it pending.
    set_action(SIGTERM, handler);
    block(SIGTERM);
    raise(SIGTERM);
    set_action(SIGTERM, SIG_DFL);
    check(pending_has(SIGTERM), "SIG_DFL leaves a pending SIGTERM");
    set_action(SIGTERM, SIG_IGN);
    check(!pending_has(SIGTERM), "SIG_IGN then discards it");
    unblock(SIGTERM);
    set_action(SIGTERM, SIG_DFL);

    // Every instance of a real-time signal, and a signalfd sees none.
    int rt = SIGRTMIN + 1;
    set_action(rt, handler);
    block(rt);
    for (int i = 0; i < 3; i++)
        kill(getpid(), rt);
    sigset_t rtset;
    sigemptyset(&rtset);
    sigaddset(&rtset, rt);
    int fd = signalfd(-1, &rtset, SFD_NONBLOCK | SFD_CLOEXEC);
    struct pollfd p = {fd, POLLIN, 0};
    check(fd >= 0 && poll(&p, 1, 0) == 1, "signalfd readable with the real-time signal pending");
    set_action(rt, SIG_IGN);
    p.revents = 0;
    check(poll(&p, 1, 0) == 0, "SIG_IGN discards every instance (signalfd not readable)");
    check(!pending_has(rt), "sigpending is empty");
    close(fd);
    unblock(rt);

    // A signal pending on another thread of the process.
    set_action(SIGUSR1, handler);
    block(SIGUSR1);
    pthread_barrier_init(&barrier, NULL, 2);
    int seen[2] = {0, 0};
    pthread_t thread;
    pthread_create(&thread, NULL, other_thread, seen);
    pthread_kill(thread, SIGUSR1);
    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
    set_action(SIGUSR1, SIG_IGN);
    pthread_barrier_wait(&barrier);
    pthread_join(thread, NULL);
    check(seen[0], "SIGUSR1 pending on the other thread");
    check(!seen[1], "SIG_IGN discards it on the other thread");
    printf("sigaction-ignore: %d failure(s)\n", failures);
    return failures != 0;
}
