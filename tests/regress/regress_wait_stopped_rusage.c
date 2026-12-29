// wait4 for a stopped or continued child fills in the child's CPU time so
// far, and the SIGCHLD of a stop carries it, as on Linux. iSH gave a zero
// rusage and zero si_utime.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double cpu_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double tv_s(struct timeval tv) {
    return tv.tv_sec + tv.tv_usec / 1e6;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);

    pid_t pid = fork();
    if (pid == 0) {
        // At least 0.3 s of CPU time, then a stop.
        volatile unsigned long x = 0;
        double start = cpu_s();
        while (cpu_s() - start < 0.3)
            x++;
        raise(SIGSTOP);
        _exit(0);
    }
    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    pid_t got = wait4(pid, &status, WUNTRACED, &ru);
    check(got == pid && WIFSTOPPED(status), "wait4(WUNTRACED) sees the stop");
    double t = tv_s(ru.ru_utime) + tv_s(ru.ru_stime);
    char what[120];
    snprintf(what, sizeof(what), "its rusage has the child's CPU time (%.3f s)", t);
    check(t >= 0.2, what);

    siginfo_t info;
    struct timespec ts = {5, 0};
    memset(&info, 0, sizeof(info));
    int sig = sigtimedwait(&set, &info, &ts);
    // si_utime and si_stime are in clock ticks of 1/100 s.
    long ticks = (long) info.si_utime + (long) info.si_stime;
    snprintf(what, sizeof(what), "the stop's SIGCHLD has the child's CPU time (%ld ticks)", ticks);
    check(sig == SIGCHLD && info.si_code == CLD_STOPPED && ticks >= 20, what);

    kill(pid, SIGCONT);
    memset(&ru, 0, sizeof(ru));
    got = wait4(pid, &status, WCONTINUED, &ru);
    t = tv_s(ru.ru_utime) + tv_s(ru.ru_stime);
    snprintf(what, sizeof(what), "wait4(WCONTINUED): the child's CPU time (%.3f s)", t);
    check(got == pid && WIFCONTINUED(status) && t >= 0.2, what);
    waitpid(pid, &status, 0);

    printf("wait-stopped-rusage: %d failure(s)\n", failures);
    return failures != 0;
}
