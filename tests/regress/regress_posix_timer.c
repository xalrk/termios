// POSIX timer syscalls, matched against arm64 Linux.
//
// One case per run (argv[1]) so a case that crashes or hangs iSH fails
// alone; run_kernel_fixes.sh runs each under a host timeout. Raw syscalls,
// so no libc timer emulation sits in between.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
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

static volatile sig_atomic_t got_sig, got_code, got_value, got_tid;
static void on_alrm(int sig, siginfo_t *si, void *uc) {
    (void) uc;
    got_tid = (sig_atomic_t) syscall(SYS_gettid);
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

// Guest timer ids and signal numbers are checked before the kernel indexes or
// stores anything with them: timer_delete had no upper bound on the id,
// timer_settime let id == TIMERS_MAX through and used an empty slot's NULL
// timer, and timer_create stored any signal number for the timer thread to
// send.
#define BAD_SIGNO 0x40814800
static void case_signo(void) {
    puts("timer_create: signal numbers");
    struct ksigevent sev = { .notify = SIGEV_SIGNAL_, .signo = BAD_SIGNO };
    int id = -1;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "SIGEV_SIGNAL, signo 0x40814800: EINVAL");
    sev.signo = 0;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "SIGEV_SIGNAL, signo 0: EINVAL");
    sev.signo = -1;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "SIGEV_SIGNAL, signo -1: EINVAL");
    sev.signo = 65;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "SIGEV_SIGNAL, signo 65: EINVAL");
    sev.notify = SIGEV_THREAD_ID_;
    sev.tid = (int) syscall(SYS_gettid);
    sev.signo = BAD_SIGNO;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "SIGEV_THREAD_ID, signo 0x40814800: EINVAL");
    // SIGEV_NONE sends nothing: its signal number is not looked at (Linux).
    sev = (struct ksigevent) { .notify = SIGEV_NONE_, .signo = BAD_SIGNO };
    long r = k_timer_create(CLOCK_MONOTONIC, &sev, &id);
    check(r == 0, "SIGEV_NONE, any signo: accepted");
    if (r == 0)
        check(k_timer_delete(id) == 0, "...and deleted");
    sev = (struct ksigevent) { .notify = SIGEV_SIGNAL_, .signo = SIGRTMIN + 2 };
    r = k_timer_create(CLOCK_MONOTONIC, &sev, &id);
    check(r == 0, "SIGEV_SIGNAL, a real-time signal: accepted");
    if (r == 0)
        k_timer_delete(id);
}

static void case_ids(void) {
    puts("timer ids out of range or never created");
    struct itimerspec v;
    const int bad[] = { TIMERS_MAX, TIMERS_MAX + 1, 1000, -1, 0x7fffffff };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char what[96];
        snprintf(what, sizeof(what), "timer_delete(%d): EINVAL", bad[i]);
        check(einval(k_timer_delete(bad[i])), what);
        snprintf(what, sizeof(what), "timer_settime(%d): EINVAL", bad[i]);
        check(einval(k_timer_settime(bad[i], 0, &in_50ms, NULL)), what);
        snprintf(what, sizeof(what), "timer_gettime(%d): EINVAL", bad[i]);
        check(einval(k_timer_gettime(bad[i], &v)), what);
        snprintf(what, sizeof(what), "timer_getoverrun(%d): EINVAL", bad[i]);
        check(einval(k_timer_getoverrun(bad[i])), what);
    }
    // An in-range slot that was never created holds a NULL timer.
    check(einval(k_timer_settime(5, 0, &in_50ms, NULL)), "timer_settime(5), never created: EINVAL");
    check(einval(k_timer_delete(5)), "timer_delete(5), never created: EINVAL");
    check(einval(k_timer_gettime(5, &v)), "timer_gettime(5), never created: EINVAL");
    // ...and one that was created and deleted.
    struct ksigevent sev = { .notify = SIGEV_NONE_ };
    int id = -1;
    if (k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0 && k_timer_delete(id) == 0) {
        check(einval(k_timer_settime(id, 0, &in_50ms, NULL)), "timer_settime on a deleted id: EINVAL");
        check(einval(k_timer_delete(id)), "timer_delete twice: EINVAL");
    } else {
        check(0, "create + delete a SIGEV_NONE timer");
    }
}

// SIGEV_THREAD_ID naming a missing thread returned EINVAL with pids_lock
// held; the next fork, kill or wait then hung.
static void case_thread_id(void) {
    puts("SIGEV_THREAD_ID naming a thread that does not exist");
    struct ksigevent sev = { .notify = SIGEV_THREAD_ID_, .signo = SIGALRM, .tid = 999999 };
    int id = -1;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "timer_create: EINVAL");
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0)
        _exit(7);
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7,
          "fork + waitpid afterwards (pids_lock was released)");
    check(kill(getpid(), 0) == 0, "kill(self, 0) afterwards");
}

// A process exits with a POSIX timer armed. Its group is freed at reap, but
// iSH left the timer's thread running into the slot inside it. The next fork
// usually got the same block back, and the stale fire read a pid and SIGALRM
// out of it and signalled a process that has no timer at all. On Linux a
// dead process's timers die with it.
static void case_stale(void) {
    puts("a timer of a process that exited never fires into another process");
    catch_alrm();
    // Leave this slot 0 holding our pid and SIGALRM, with no timer in it.
    struct ksigevent sev = { .signo = SIGALRM, .notify = SIGEV_SIGNAL_ };
    int id = -1;
    k_timer_create(CLOCK_MONOTONIC, &sev, &id);
    k_timer_delete(id);
    int fired = 0;
    for (int round = 0; round < 5 && !fired; round++) {
        fflush(stdout);
        pid_t a = fork();
        if (a == 0) {
            // Takes a free slot, arms 200 ms, exits at once.
            int cid = -1;
            k_timer_create(CLOCK_MONOTONIC, &sev, &cid);
            struct itimerspec in_200ms = { .it_value = { 0, 200 * 1000 * 1000 } };
            k_timer_settime(cid, 0, &in_200ms, NULL);
            _exit(0);
        }
        int status;
        waitpid(a, &status, 0);
        // Reaped: a's group is freed. b is the next fork: its group is
        // likely a's block.
        pid_t b = fork();
        if (b == 0) {
            usleep(600 * 1000);
            _exit(0);
        }
        for (int i = 0; i < 60 && !got_sig; i++)
            usleep(10 * 1000);
        fired = got_sig != 0;
        waitpid(b, &status, 0);
    }
    check(!fired, "no SIGALRM reached a process without a timer");
}

// Children exit while fast interval timers fire into them, so the timer
// thread races the group's death. Nothing may crash or hang, and no signal
// may leak to the parent.
static volatile sig_atomic_t child_ticks;
static void on_child_alrm(int sig) { (void) sig; child_ticks++; }
static void case_exit(void) {
    puts("processes exit with fast interval timers armed");
    catch_alrm();
    int bad = 0, done = 0;
    for (int round = 0; round < 40; round++) {
        fflush(stdout);
        pid_t kids[4];
        for (int k = 0; k < 4; k++) {
            kids[k] = fork();
            if (kids[k] == 0) {
                signal(SIGALRM, on_child_alrm);
                struct ksigevent sev = { .signo = SIGALRM, .notify = SIGEV_SIGNAL_ };
                for (int t = 0; t < 3; t++) {
                    int cid = -1;
                    if (k_timer_create(CLOCK_MONOTONIC, &sev, &cid) != 0)
                        _exit(3);
                    struct itimerspec fast = { .it_value = { 0, 1000 * 1000 }, .it_interval = { 0, 1000 * 1000 } };
                    if (k_timer_settime(cid, 0, &fast, NULL) != 0)
                        _exit(4);
                }
                for (volatile int spin = 0; spin < 200000 + (getpid() % 7) * 5000; spin++) {}
                _exit(0);
            }
        }
        for (int k = 0; k < 4; k++) {
            int status = -1;
            if (kids[k] > 0 && waitpid(kids[k], &status, 0) == kids[k]) {
                done++;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                    bad++;
            } else {
                bad++;
            }
        }
    }
    char what[96];
    snprintf(what, sizeof what, "%d children exited cleanly, %d did not", done - bad, bad);
    check(bad == 0, what);
    usleep(100 * 1000);
    check(got_sig == 0, "no SIGALRM reached the parent");
}

// SIGEV_THREAD_ID sends the signal to the named thread of this process.
// iSH accepted any existing tid and then signalled the group leader.
static volatile int idle_stop;
static volatile sig_atomic_t idle_tid;
static void *idle_thread(void *arg) {
    (void) arg;
    idle_tid = (sig_atomic_t) syscall(SYS_gettid);
    while (!idle_stop) {
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}
static void case_thread_tid(void) {
    puts("SIGEV_THREAD_ID names a thread of this process");
    catch_alrm();
    pthread_t t;
    pthread_create(&t, NULL, idle_thread, NULL);
    for (int i = 0; i < 200 && idle_tid == 0; i++)
        usleep(5 * 1000);
    struct ksigevent sev = { .notify = SIGEV_THREAD_ID_, .signo = SIGALRM, .tid = idle_tid };
    int id = -1;
    check(k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0, "timer_create for the other thread");
    check(k_timer_settime(id, 0, &in_50ms, NULL) == 0, "timer_settime 50 ms");
    check(wait_alrm(), "SIGALRM delivered");
    check(got_tid == idle_tid, "the handler ran on the named thread");
    k_timer_delete(id);
    idle_stop = 1;
    pthread_join(t, NULL);

    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        pause();
        _exit(0);
    }
    sev.tid = child;
    check(einval(k_timer_create(CLOCK_MONOTONIC, &sev, &id)), "a thread of another process: EINVAL");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
}

// A fast SIGCONT timer while this thread keeps rearming and reading it. The
// timer thread held the timer's lock and took the group lock to send
// SIGCONT, while timer_settime held the group lock and took the timer's lock:
// a lock-order inversion that froze the process.
static void case_lock_order(void) {
    puts("rearming a fast SIGCONT timer while it fires");
    struct ksigevent sev = { .notify = SIGEV_SIGNAL_, .signo = SIGCONT };
    int id = -1;
    check(k_timer_create(CLOCK_MONOTONIC, &sev, &id) == 0, "timer_create");
    // Fire at once and then every 50 us, so the timer thread is sending a
    // signal whenever this thread is inside timer_settime.
    const struct itimerspec fast = { .it_value = { 0, 1 }, .it_interval = { 0, 50 * 1000 } };
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long rounds = 0;
    int bad = 0;
    do {
        struct itimerspec v;
        if (k_timer_settime(id, 0, &fast, NULL) != 0 || k_timer_gettime(id, &v) != 0)
            bad++;
        rounds++;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 < 2000);
    char what[96];
    snprintf(what, sizeof what, "%ld rearms in 2 s without a hang, %d failed", rounds, bad);
    check(bad == 0, what);
    check(k_timer_delete(id) == 0, "timer_delete");
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "";
    if (!strcmp(which, "normal")) case_normal();
    else if (!strcmp(which, "fork")) case_fork();
    else if (!strcmp(which, "signo")) case_signo();
    else if (!strcmp(which, "ids")) case_ids();
    else if (!strcmp(which, "thread_id")) case_thread_id();
    else if (!strcmp(which, "stale")) case_stale();
    else if (!strcmp(which, "exit")) case_exit();
    else if (!strcmp(which, "thread_tid")) case_thread_tid();
    else if (!strcmp(which, "lock_order")) case_lock_order();
    else {
        fprintf(stderr, "usage: %s normal|fork|signo|ids|thread_id|stale|exit|thread_tid|lock_order\n", argv[0]);
        return 2;
    }
    printf("%s: %d failure(s)\n", which, failures);
    return failures ? 1 : 0;
}
