// signalfd fills a POSIX timer's signal as Linux does: ssi_code SI_TIMER,
// the timer's id in ssi_tid, its overrun in ssi_overrun, the value in
// ssi_int, and ssi_pid 0. iSH put the id and overrun in ssi_pid and
// ssi_uid. alarm()'s SIGALRM has ssi_code SI_KERNEL (iSH gave SI_TIMER).
// The read waiting for the alarm must also see it when it comes just as a
// one-second slice of the wait ends.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    alarm(30);
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN + 1);
    sigaddset(&set, SIGALRM);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int sfd = signalfd(-1, &set, 0);
    if (sfd < 0) {
        perror("signalfd");
        return 2;
    }

    // A second timer first, so the id tested is not 0.
    struct sigevent ev = {0};
    ev.sigev_notify = SIGEV_NONE;
    timer_t unused;
    timer_create(CLOCK_MONOTONIC, &ev, &unused);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGRTMIN + 1;
    ev.sigev_value.sival_int = 4321;
    timer_t timer;
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) != 0) {
        perror("timer_create");
        return 2;
    }
    struct itimerspec its = {{0, 0}, {0, 20 * 1000 * 1000}};
    timer_settime(timer, 0, &its, NULL);
    struct signalfd_siginfo si;
    memset(&si, 0xa5, sizeof(si));
    ssize_t n = read(sfd, &si, sizeof(si));
    printf("    timer %ld: signo %u code %d tid %u pid %u uid %u overrun %u int %d\n",
            (long) (intptr_t) timer, si.ssi_signo, si.ssi_code, si.ssi_tid, si.ssi_pid, si.ssi_uid,
            si.ssi_overrun, si.ssi_int);
    check(n == sizeof(si) && si.ssi_signo == (unsigned) SIGRTMIN + 1 && si.ssi_code == SI_TIMER,
            "the timer's signal: SI_TIMER");
    check(si.ssi_tid == (unsigned) (intptr_t) timer, "ssi_tid is the timer's id");
    check(si.ssi_pid == 0 && si.ssi_uid == 0 && si.ssi_overrun == 0, "ssi_pid, ssi_uid and ssi_overrun 0");
    check(si.ssi_int == 4321, "ssi_int is the value given");

    // A few rounds: the alarm comes a second after the read starts to wait,
    // as a slice of that wait ends (a wakeup then was lost, and the read
    // slept for ever).
    int alarms = 0;
    for (int round = 0; round < 4; round++) {
        alarm(1);
        memset(&si, 0xa5, sizeof(si));
        n = read(sfd, &si, sizeof(si));
        if (round == 0)
            printf("    alarm: signo %u code %d\n", si.ssi_signo, si.ssi_code);
        alarms += n == sizeof(si) && si.ssi_signo == SIGALRM && si.ssi_code == SI_KERNEL;
    }
    check(alarms == 4, "alarm's SIGALRM: SI_KERNEL, each of 4 rounds");

    printf("signalfd-timer: %d failure(s)\n", failures);
    return failures != 0;
}
