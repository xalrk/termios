// Signals pending together are taken as Linux takes them: a synchronous one
// (SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS) first, then the lowest
// numbered, whatever order they were sent in. iSH took them in the order
// sent. Each case blocks every signal, sends a few to this thread and to
// the process, and unblocks them at once; the handlers note the order.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile int order[16];
static volatile int count;
static void handler(int sig) {
    if (count < 16)
        order[count++] = sig;
}

static int failures;

static void run(const char *what, const int *sigs, int n, const int *want, int to_process) {
    sigset_t all, old;
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, &old);
    count = 0;
    for (int i = 0; i < n; i++) {
        if (to_process && i % 2 == 1)
            kill(getpid(), sigs[i]);
        else
            syscall(SYS_tgkill, getpid(), (pid_t) syscall(SYS_gettid), sigs[i]);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    int ok = count == n;
    for (int i = 0; ok && i < n; i++)
        ok = order[i] == want[i];
    printf("  %s  %s:", ok ? "PASS" : "FAIL", what);
    for (int i = 0; i < count; i++)
        printf(" %d", order[i]);
    printf("\n");
    failures += !ok;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigfillset(&sa.sa_mask);
    int handled[] = {SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGUSR1, SIGSEGV, SIGUSR2, SIGTERM};
    for (unsigned i = 0; i < sizeof(handled) / sizeof(handled[0]); i++)
        sigaction(handled[i], &sa, NULL);

    {
        int sigs[] = {SIGTERM, SIGUSR2, SIGINT, SIGUSR1};
        int want[] = {SIGINT, SIGUSR1, SIGUSR2, SIGTERM};
        run("lowest first, sent to the thread", sigs, 4, want, 0);
    }
    {
        int sigs[] = {SIGQUIT, SIGTERM, SIGHUP, SIGUSR2};
        // The thread's own (QUIT, HUP) before the process's (TERM, USR2).
        int want[] = {SIGHUP, SIGQUIT, SIGUSR2, SIGTERM};
        run("lowest first in each queue, the thread's queue first", sigs, 4, want, 1);
    }
    {
        int sigs[] = {SIGHUP, SIGINT, SIGSEGV, SIGILL};
        int want[] = {SIGILL, SIGSEGV, SIGHUP, SIGINT};
        run("synchronous signals first", sigs, 4, want, 0);
    }
    {
        int sigs[] = {SIGUSR1, SIGTRAP, SIGHUP};
        int want[] = {SIGTRAP, SIGHUP, SIGUSR1};
        run("SIGTRAP before a lower signal", sigs, 3, want, 0);
    }
    printf("signal-order: %d failure(s)\n", failures);
    return failures != 0;
}
