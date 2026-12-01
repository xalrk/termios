// A process ended by exit_group from a thread other than its leader reports
// that status to its parent, whatever the leader is doing at the time:
// blocked in pthread_join, blocked in a futex wait, already gone through
// pthread_exit, or busy with many other threads running (as a Go program
// exits). Each case runs in a child; the parent checks waitpid and waitid.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void *exit_later(void *arg) {
    sleep_ms(100);
    syscall(SYS_exit_group, (int) (long) arg);
    return NULL;
}

static volatile int spin_stop;
static volatile unsigned long spin_count;
static void *spinner(void *arg) {
    (void) arg;
    while (!spin_stop)
        spin_count++;
    return NULL;
}

static int word;

static void child(int mode) {
    pthread_t t;
    switch (mode) {
    case 0: // leader in pthread_join
        pthread_create(&t, NULL, exit_later, (void *) 7L);
        pthread_join(t, NULL);
        break;
    case 1: // leader in a futex wait
        pthread_create(&t, NULL, exit_later, (void *) 7L);
        syscall(SYS_futex, &word, 128 /* FUTEX_WAIT_PRIVATE */, 0, NULL, NULL, 0);
        break;
    case 2: // leader already gone
        pthread_create(&t, NULL, exit_later, (void *) 7L);
        syscall(SYS_exit, 0);
        break;
    case 3: // eight busy threads, one exits the process
        for (int i = 0; i < 8; i++)
            pthread_create(&t, NULL, spinner, NULL);
        pthread_create(&t, NULL, exit_later, (void *) 7L);
        for (;;)
            sleep_ms(1000);
    case 4: // the leader exits with 3 while other threads run
        for (int i = 0; i < 4; i++)
            pthread_create(&t, NULL, spinner, NULL);
        sleep_ms(100);
        syscall(SYS_exit_group, 3);
        break;
    }
    _exit(99);
}

// regress_group_exit [mode...]: run the given cases (default: all).
int main(int argc, char **argv) {
    static const char *const names[] = {
        "leader in pthread_join", "leader in futex wait", "leader already exited",
        "eight busy threads", "leader exits with others running",
    };
    static const int want[] = {7, 7, 7, 7, 3};
    for (int mode = 0; mode < 5; mode++) {
        int wanted = argc == 1;
        for (int i = 1; i < argc; i++)
            wanted |= atoi(argv[i]) == mode;
        if (!wanted)
            continue;
        for (int how = 0; how < 2; how++) {
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0)
                child(mode);
            char what[128];
            if (how == 0) {
                int status = -1;
                pid_t got = waitpid(pid, &status, 0);
                snprintf(what, sizeof what, "%s, waitpid: exit %d (want %d)", names[mode],
                         WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), want[mode]);
                check(got == pid && WIFEXITED(status) && WEXITSTATUS(status) == want[mode], what);
            } else {
                siginfo_t info;
                memset(&info, 0, sizeof info);
                int r = waitid(P_PID, pid, &info, WEXITED);
                snprintf(what, sizeof what, "%s, waitid: code %d status %d (want CLD_EXITED %d)", names[mode],
                         info.si_code, info.si_status, want[mode]);
                check(r == 0 && info.si_code == CLD_EXITED && info.si_status == want[mode], what);
            }
        }
    }
    printf("group-exit: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
