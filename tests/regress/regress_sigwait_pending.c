// A signal stays pending exactly while an instance of it is still queued, as
// on Linux, after sigtimedwait or a signalfd read takes one.
//
// 1. SIGCHLD blocked, two children exit and are reaped: the two SIGCHLDs
//    coalesce (a standard signal), so sigtimedwait returns SIGCHLD and a
//    second one times out. The guest used to take the signal but leave its
//    pending bit set: the second call returned EINTR at once (musl's sigwait
//    then spins), sigpending still reported it, and once SIGCHLD was
//    unblocked every blocking call of the thread ended with EINTR.
// 2. A real-time signal sent three times while blocked: a signalfd for it
//    stays readable until the third instance is read. The guest cleared the
//    bit with the first read, so the signalfd read "not ready" while two
//    instances waited.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static void child_exits(void) {
    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    int status;
    waitpid(pid, &status, 0);
}

static int pending_has(int sig) {
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, sig);
}

static void sigchld_case(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    child_exits();
    child_exits();
    check(pending_has(SIGCHLD), "SIGCHLD pending after two children exited");

    struct timespec wait = {0, 100 * 1000000};
    int sig = sigtimedwait(&set, NULL, &wait);
    check(sig == SIGCHLD, "first sigtimedwait returns SIGCHLD");
    errno = 0;
    sig = sigtimedwait(&set, NULL, &wait);
    int err = errno;
    check(sig == -1 && err == EAGAIN, "second sigtimedwait times out (the two coalesced)");
    check(err != EINTR, "second sigtimedwait is not interrupted");
    check(!pending_has(SIGCHLD), "sigpending is empty after the wait");

    sigprocmask(SIG_UNBLOCK, &set, NULL);
    struct timespec nap = {0, 100 * 1000000};
    check(nanosleep(&nap, NULL) == 0, "nanosleep after unblocking runs to its end");
    check(poll(NULL, 0, 100) == 0, "poll after unblocking runs to its end");
}

static int readable(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

static void realtime_case(void) {
    int rt = SIGRTMIN;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, rt);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    check(fd >= 0, "signalfd for a real-time signal");
    for (int i = 0; i < 3; i++)
        kill(getpid(), rt);
    static const char *const nth[] = {"first", "second", "third"};
    for (int i = 0; i < 3; i++) {
        char what[96];
        snprintf(what, sizeof what, "signalfd readable before the %s read", nth[i]);
        check(readable(fd), what);
        struct signalfd_siginfo info;
        snprintf(what, sizeof what, "the %s read returns the signal", nth[i]);
        check(read(fd, &info, sizeof info) == (ssize_t) sizeof info && (int) info.ssi_signo == rt, what);
    }
    check(!readable(fd), "signalfd not readable after the third read");
    struct signalfd_siginfo info;
    errno = 0;
    check(read(fd, &info, sizeof info) == -1 && errno == EAGAIN, "a fourth read fails with EAGAIN");
    check(!pending_has(rt), "sigpending is empty after the reads");
    close(fd);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(30);
    sigchld_case();
    realtime_case();
    printf("sigwait-pending: %d failure(s)\n", failures);
    return failures != 0;
}
