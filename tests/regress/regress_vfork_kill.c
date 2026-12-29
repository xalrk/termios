// A process waiting in vfork for its child to exec or exit ends at once when
// it is sent SIGKILL, or a signal whose default action ends it, as on Linux
// (a killable wait). iSH ignored every signal there until the child was
// done.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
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

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// A process whose vfork child sleeps 3 s: sent sig after 300 ms, it must
// end with it well before the child is done.
static void case_signal(int sig) {
    pid_t victim = fork();
    if (victim == 0) {
        pid_t child = vfork();
        if (child == 0) {
            struct timespec ts = {3, 0};
            nanosleep(&ts, NULL);
            _exit(0);
        }
        _exit(5);
    }
    sleep_ms(300);
    double start = now_s();
    kill(victim, sig);
    int status = 0;
    waitpid(victim, &status, 0);
    double took = now_s() - start;
    char what[160];
    snprintf(what, sizeof(what), "%s ends a process waiting in vfork (%.2f s, %s %d)", strsignal(sig), took,
             WIFSIGNALED(status) ? "signal" : "exit", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    check(WIFSIGNALED(status) && WTERMSIG(status) == sig && took < 1.5, what);
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    case_signal(SIGKILL);
    case_signal(SIGTERM);
    // The vfork children sleep out their 3 s on their own.
    sleep_ms(3200);
    printf("vfork-kill: %d failure(s)\n", failures);
    return failures != 0;
}
