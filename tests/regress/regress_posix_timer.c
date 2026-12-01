// POSIX timer syscalls, matched against arm64 Linux.
//
// One case per run (argv[1]) so a case that crashes or hangs iSH fails
// alone; run_kernel_fixes.sh runs each under a host timeout. Raw syscalls,
// so no libc timer emulation sits in between.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TIMERS_MAX 16       // kernel/task.h

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// The kernel's struct sigevent (no libc translation in between).
struct ksigevent {
    union { int sival_int; void *sival_ptr; } value;
    int signo;
    int notify;
    int tid;
    char pad[64 - 2 * sizeof(int) - sizeof(int) - sizeof(void *)];
};
#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_ 1
#define SIGEV_THREAD_ID_ 4

static long k_timer_create(clockid_t clock, struct ksigevent *sev, int *id) {
    return syscall(SYS_timer_create, clock, sev, id);
}
static long k_timer_settime(int id, int flags, const struct itimerspec *v, struct itimerspec *old) {
    return syscall(SYS_timer_settime, id, flags, v, old);
}
static long k_timer_gettime(int id, struct itimerspec *v) {
    return syscall(SYS_timer_gettime, id, v);
}
static long k_timer_getoverrun(int id) {
    return syscall(SYS_timer_getoverrun, id);
}
static long k_timer_delete(int id) {
    return syscall(SYS_timer_delete, id);
}
static int einval(long r) { return r == -1 && errno == EINVAL; }

static const struct itimerspec in_50ms = { .it_value = { 0, 50 * 1000 * 1000 } };

static volatile sig_atomic_t got_sig, got_code, got_value;
static void on_alrm(int sig, siginfo_t *si, void *uc) {
    (void) uc;
    got_sig = sig;
    got_code = si->si_code;
    got_value = si->si_value.sival_int;
}
static void catch_alrm(void) {
    struct sigaction sa = { .sa_sigaction = on_alrm, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    got_sig = got_code = got_value = 0;
}
// Waits up to 2 s for SIGALRM.
static int wait_alrm(void) {
    for (int i = 0; i < 200 && !got_sig; i++)
        usleep(10 * 1000);
    return got_sig == SIGALRM;
}

static void case_normal(void) {
    puts("normal path: SIGEV_SIGNAL SIGALRM, settime, delivery, delete");
    catch_alrm();
    struct ksigevent sev = { .notify = SIGEV_SIGNAL_, .signo = SIGALRM, .value.sival_int = 4242 };
    int id = -1;
    check(k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0, "timer_create");
    struct itimerspec v;
    check(k_timer_settime(id, 0, &in_50ms, NULL) == 0, "timer_settime 50 ms");
    check(k_timer_gettime(id, &v) == 0, "timer_gettime");
    check(k_timer_getoverrun(id) == 0, "timer_getoverrun");
    check(wait_alrm(), "SIGALRM delivered");
    check(got_code == SI_TIMER, "si_code SI_TIMER");
    check(got_value == 4242, "si_value from the sigevent");
    check(k_timer_delete(id) == 0, "timer_delete");
    check(einval(k_timer_delete(id)), "timer_delete again: EINVAL");

    puts("timeout(1)'s form: timer_create(clock, NULL, &id)");
    catch_alrm();
    id = -1;
    check(k_timer_create(CLOCK_REALTIME, NULL, &id) == 0, "timer_create(NULL sigevent)");
    check(k_timer_settime(id, 0, &in_50ms, NULL) == 0, "timer_settime 50 ms");
    check(wait_alrm(), "SIGALRM delivered");
    check(got_value == id, "si_value is the timer id");
    check(k_timer_delete(id) == 0, "timer_delete");

    puts("SIGEV_THREAD_ID to this thread");
    catch_alrm();
    sev = (struct ksigevent) { .notify = SIGEV_THREAD_ID_, .signo = SIGALRM, .tid = (int) syscall(SYS_gettid) };
    check(k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0, "timer_create");
    check(k_timer_settime(id, 0, &in_50ms, NULL) == 0, "timer_settime 50 ms");
    check(wait_alrm(), "SIGALRM delivered");
    check(k_timer_delete(id) == 0, "timer_delete");

    puts("setitimer");
    catch_alrm();
    struct itimerval it = { .it_value = { 0, 50 * 1000 } };
    check(setitimer(ITIMER_REAL, &it, NULL) == 0, "setitimer 50 ms");
    check(wait_alrm(), "SIGALRM delivered");
}

// A forked child starts with no POSIX timers. iSH copied the parent's slots,
// so the child's calls acted on (and timer_delete freed) the parent's timer.
static void case_fork(void) {
    puts("a forked child does not inherit POSIX timers");
    struct ksigevent sev = { .notify = SIGEV_NONE_ };
    int id = -1;
    check(k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0, "parent: timer_create");
    const struct itimerspec in_10s = { .it_value = { 10, 0 } };
    check(k_timer_settime(id, 0, &in_10s, NULL) == 0, "parent: timer_settime 10 s");
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        struct itimerspec v;
        int bad = 0;
        if (!einval(k_timer_gettime(id, &v))) bad |= 1;
        if (!einval(k_timer_settime(id, 0, &in_50ms, NULL))) bad |= 2;
        if (!einval(k_timer_delete(id))) bad |= 4;
        _exit(bad);
    }
    int status = -1;
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "fork + waitpid");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 1) == 0, "child: timer_gettime on the parent's id: EINVAL");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 2) == 0, "child: timer_settime on the parent's id: EINVAL");
    check(WIFEXITED(status) && (WEXITSTATUS(status) & 4) == 0, "child: timer_delete on the parent's id: EINVAL");
    struct itimerspec v;
    check(k_timer_gettime(id, &v) == 0 && v.it_value.tv_sec >= 5, "parent: its timer is still armed");
    check(k_timer_delete(id) == 0, "parent: timer_delete");
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "";
    if (!strcmp(which, "normal")) case_normal();
    else if (!strcmp(which, "fork")) case_fork();
    else {
        fprintf(stderr, "usage: %s normal|fork\n", argv[0]);
        return 2;
    }
    printf("%s: %d failure(s)\n", which, failures);
    return failures ? 1 : 0;
}
