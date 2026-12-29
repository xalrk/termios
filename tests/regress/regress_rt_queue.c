// Real-time signals queue one instance per send, in order, up to
// RLIMIT_SIGPENDING, as on Linux. Past the limit, tgkill fails with EAGAIN;
// kill() of a signal with no instance queued still succeeds and the signal
// arrives once; a standard signal is never refused. The guest queued
// real-time signals without limit, so a loop sending them could exhaust the
// app's memory.
//
// The limit is lowered to 64 first, so reaching it is cheap. Linux counts
// the signals queued for the whole user against it, the guest those of the
// process, so the number queued before EAGAIN is at most 64 natively and
// exactly 64 in the guest. Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define LIMIT 64

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static int tgkill_self(int sig) {
    return (int) syscall(SYS_tgkill, getpid(), (pid_t) syscall(SYS_gettid), sig);
}

// Takes every pending signal of set without waiting; counts each of a and b.
static void drain(const sigset_t *set, int a, int b, int *count_a, int *count_b, int *in_order) {
    struct timespec now = {0, 0};
    siginfo_t info;
    int last = 0, sig;
    *count_a = *count_b = 0;
    *in_order = 1;
    while ((sig = sigtimedwait(set, &info, &now)) > 0) {
        if (sig < last)
            *in_order = 0;
        last = sig;
        if (sig == a)
            ++*count_a;
        else if (sig == b)
            ++*count_b;
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(30);
    struct rlimit limit = {LIMIT, LIMIT};
    check(setrlimit(RLIMIT_SIGPENDING, &limit) == 0, "RLIMIT_SIGPENDING lowered to 64");

    int rt = SIGRTMIN + 2, rt2 = SIGRTMIN + 3;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, rt);
    sigaddset(&set, rt2);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);

    // Ordinary queueing: three instances, three deliveries.
    int sent = 0;
    for (int i = 0; i < 3; i++)
        sent += tgkill_self(rt) == 0;
    int count, count2, in_order;
    drain(&set, rt, rt2, &count, &count2, &in_order);
    check(sent == 3 && count == 3, "three instances sent, three taken");

    // Up to the limit, then EAGAIN.
    sent = 0;
    int err = 0;
    for (int i = 0; i <= LIMIT; i++) {
        errno = 0;
        if (tgkill_self(rt) != 0) {
            err = errno;
            break;
        }
        sent++;
    }
    check(sent > 0 && sent <= LIMIT, "instances queue up to the limit");
    check(err == EAGAIN, "the next tgkill fails with EAGAIN");
    errno = 0;
    check(tgkill_self(rt2) == -1 && errno == EAGAIN, "tgkill of another real-time signal fails too");
    check(tgkill_self(SIGUSR1) == 0, "a standard signal is not refused");
    check(kill(getpid(), rt2) == 0 && kill(getpid(), rt2) == 0,
          "kill() of another real-time signal succeeds twice");

    int usr1 = 0;
    {
        struct timespec now = {0, 0};
        sigset_t one;
        sigemptyset(&one);
        sigaddset(&one, SIGUSR1);
        usr1 = sigtimedwait(&one, NULL, &now) == SIGUSR1;
    }
    check(usr1, "the standard signal is pending");
    drain(&set, rt, rt2, &count, &count2, &in_order);
    check(count == sent, "every queued instance of the first signal taken");
    check(count2 == 1, "the other signal, sent by kill() past the limit, arrives once");
    check(in_order, "taken lowest signal number first");

    // Below the limit again.
    check(tgkill_self(rt) == 0, "tgkill queues again once taken");
    drain(&set, rt, rt2, &count, &count2, &in_order);
    check(count == 1 && count2 == 0, "one instance taken");

    printf("rt-queue: %d failure(s)\n", failures);
    return failures != 0;
}
