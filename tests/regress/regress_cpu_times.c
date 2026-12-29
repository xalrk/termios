// The CPU time of a process and of its children, through every interface
// that reports it: times(), getrusage(RUSAGE_SELF, RUSAGE_THREAD and
// RUSAGE_CHILDREN), clock_gettime(CLOCK_PROCESS_CPUTIME_ID), fields 14 to 17
// of /proc/self/stat, wait4's rusage and the SIGCHLD siginfo. iSH printed
// zeros in /proc/PID/stat, wrote struct tms with 4-byte fields (the children's
// times read as memory nobody wrote), gave the caller's own times as its
// children's, counted the calling thread only for the process, returned 0
// from times(), and put si_utime 4 bytes before where AArch64 Linux has it.
// The interpreter is slow and runners are busy, so the bounds are wide:
// readings agree within 50 % and lie between a fraction of the work done and
// 30 s.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double ticks_per_second;

static double clock_seconds(clockid_t clock) {
    struct timespec ts = {0, 0};
    if (clock_gettime(clock, &ts) != 0)
        return -1;
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double timeval_seconds(struct timeval tv) {
    return tv.tv_sec + tv.tv_usec / 1e6;
}

// Busy for ms milliseconds of wall time.
static volatile unsigned long sink;
static void spin_ms(int ms) {
    double end = clock_seconds(CLOCK_MONOTONIC) + ms / 1000.0;
    while (clock_seconds(CLOCK_MONOTONIC) < end) {
        for (int i = 0; i < 10000; i++)
            sink += i;
    }
}

// Whether a and b are within 50 % of each other (and both positive).
static int agree(double a, double b) {
    return a > 0 && b > 0 && a <= b * 1.5 && b <= a * 1.5;
}

static int in_range(double t, double low) {
    return t >= low && t <= 30;
}

// Fields 14 to 17 of /proc/self/stat (utime, stime, cutime, cstime), in
// seconds. Returns 0 when the file cannot be read or parsed.
static int proc_stat_times(double out[4]) {
    char buf[4096];
    FILE *f = fopen("/proc/self/stat", "r");
    if (f == NULL)
        return 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    if (p == NULL)
        return 0;
    p += 2;
    // p is at field 3; field 14 is eleven fields on.
    for (int field = 3; field < 14; field++) {
        p = strchr(p, ' ');
        if (p == NULL)
            return 0;
        p++;
    }
    long long v[4];
    if (sscanf(p, "%lld %lld %lld %lld", &v[0], &v[1], &v[2], &v[3]) != 4)
        return 0;
    for (int i = 0; i < 4; i++)
        out[i] = v[i] / ticks_per_second;
    return 1;
}

struct spin_arg {
    int ms;
    double thread_time;
};
static void *spinner(void *varg) {
    struct spin_arg *arg = varg;
    spin_ms(arg->ms);
    arg->thread_time = clock_seconds(CLOCK_THREAD_CPUTIME_ID);
    return NULL;
}

static int live_ready, live_stop;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static void *spin_then_wait(void *varg) {
    struct spin_arg *arg = varg;
    spin_ms(arg->ms);
    arg->thread_time = clock_seconds(CLOCK_THREAD_CPUTIME_ID);
    pthread_mutex_lock(&lock);
    live_ready = 1;
    pthread_cond_broadcast(&cond);
    while (!live_stop)
        pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

int main(void) {
    alarm(120);
    setvbuf(stdout, NULL, _IONBF, 0);
    ticks_per_second = sysconf(_SC_CLK_TCK);
    if (ticks_per_second <= 0)
        ticks_per_second = 100;

    // The return value of times() is clock ticks since some point: it
    // advances with real time.
    struct tms tms;
    clock_t r0 = times(&tms);
    struct timespec pause_ts = {0, 300000000};
    nanosleep(&pause_ts, NULL);
    clock_t r1 = times(&tms);
    double elapsed = (r1 - r0) / ticks_per_second;
    printf("    times() returned %lld, then %lld 0.3 s later\n", (long long) r0, (long long) r1);
    check(elapsed >= 0.2 && elapsed <= 5, "the return value of times() advances with real time");

    // Two threads spin about half a second each, one exits, the other
    // waits; this thread spins too.
    struct spin_arg exiting = {.ms = 500}, live = {.ms = 500};
    pthread_t exiting_thread, live_thread;
    pthread_create(&exiting_thread, NULL, spinner, &exiting);
    pthread_create(&live_thread, NULL, spin_then_wait, &live);
    spin_ms(300);
    double main_clock = clock_seconds(CLOCK_THREAD_CPUTIME_ID);
    pthread_join(exiting_thread, NULL);
    pthread_mutex_lock(&lock);
    while (!live_ready)
        pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    double work = main_clock + exiting.thread_time + live.thread_time;
    printf("    thread clocks: this thread %.3f, the one that exited %.3f, the live one %.3f\n",
            main_clock, exiting.thread_time, live.thread_time);

    struct rusage self, thread;
    int self_ok = getrusage(RUSAGE_SELF, &self) == 0;
    int thread_ok = getrusage(RUSAGE_THREAD, &thread) == 0;
    double clock_process = clock_seconds(CLOCK_PROCESS_CPUTIME_ID);
    clock_t r2 = times(&tms);
    (void) r2;
    double tms_self = (tms.tms_utime + tms.tms_stime) / ticks_per_second;
    double stat[4] = {-1, -1, -1, -1};
    int stat_ok = proc_stat_times(stat);
    double ru_self = timeval_seconds(self.ru_utime) + timeval_seconds(self.ru_stime);
    double ru_thread = timeval_seconds(thread.ru_utime) + timeval_seconds(thread.ru_stime);
    double stat_self = stat[0] + stat[1];
    printf("    process: times %.2f (user %.2f), RUSAGE_SELF %.3f (user %.3f), "
            "CLOCK_PROCESS_CPUTIME_ID %.3f, /proc/self/stat %.2f (user %.2f)\n",
            tms_self, tms.tms_utime / ticks_per_second, ru_self, timeval_seconds(self.ru_utime),
            clock_process, stat_self, stat[0]);
    printf("    this thread: RUSAGE_THREAD %.3f\n", ru_thread);
    printf("    children before any wait: times %.2f %.2f, /proc/self/stat %.2f %.2f\n",
            tms.tms_cutime / ticks_per_second, tms.tms_cstime / ticks_per_second, stat[2], stat[3]);

    check(in_range(work, 0.3), "the three threads' own clocks add up to some work");
    check(in_range(clock_process, 0.3) && agree(clock_process, work),
            "CLOCK_PROCESS_CPUTIME_ID: every thread, the exited one included");
    check(self_ok && in_range(ru_self, 0.3) && agree(ru_self, work),
            "getrusage(RUSAGE_SELF): every thread, the exited one included");
    check(in_range(tms_self, 0.3) && agree(tms_self, work), "times(): every thread, the exited one included");
    check(stat_ok && in_range(stat_self, 0.3) && agree(stat_self, work),
            "/proc/self/stat utime + stime: every thread, the exited one included");
    check(thread_ok && in_range(ru_thread, 0.1) && agree(ru_thread, main_clock) && ru_thread < ru_self * 0.8,
            "getrusage(RUSAGE_THREAD): the calling thread only");
    check(self_ok && timeval_seconds(self.ru_utime) >= ru_self / 2, "a busy loop is mostly user time");
    check(tms.tms_cutime == 0 && tms.tms_cstime == 0, "times(): no children's time before any child");

    pthread_mutex_lock(&lock);
    live_stop = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(live_thread, NULL);

    // A child with two threads works and exits; its time shows as the
    // children's only once it has been waited for.
    sigset_t chld;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chld, NULL);
    pid_t child = fork();
    if (child == 0) {
        struct spin_arg arg = {.ms = 300};
        pthread_t t;
        pthread_create(&t, NULL, spinner, &arg);
        pthread_join(t, NULL);
        spin_ms(200);
        _exit(0);
    }
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    struct timespec limit = {60, 0};
    int got_sigchld = sigtimedwait(&chld, &info, &limit) == SIGCHLD;
    siginfo_t zombie;
    memset(&zombie, 0, sizeof(zombie));
    waitid(P_PID, child, &zombie, WEXITED | WNOWAIT);
    struct rusage children_before;
    getrusage(RUSAGE_CHILDREN, &children_before);
    times(&tms);
    double before_stat[4] = {-1, -1, -1, -1};
    proc_stat_times(before_stat);
    printf("    children before the wait: times %.2f, RUSAGE_CHILDREN %.3f, /proc/self/stat %.2f\n",
            (tms.tms_cutime + tms.tms_cstime) / ticks_per_second,
            timeval_seconds(children_before.ru_utime) + timeval_seconds(children_before.ru_stime),
            before_stat[2] + before_stat[3]);
    check(tms.tms_cutime == 0 && tms.tms_cstime == 0 && timeval_seconds(children_before.ru_utime) == 0 &&
            timeval_seconds(children_before.ru_stime) == 0 && before_stat[2] == 0 && before_stat[3] == 0,
            "an exited child that was not waited for is not in the children's time");

    double sigchld_time = (info.si_utime + info.si_stime) / ticks_per_second;
    printf("    SIGCHLD: si_pid %d, si_utime %lld, si_stime %lld\n", info.si_pid,
            (long long) info.si_utime, (long long) info.si_stime);
    check(got_sigchld && info.si_pid == child && in_range(sigchld_time, 0.15),
            "the SIGCHLD siginfo carries the child's CPU time, its exited thread included");

    struct rusage waited;
    int status = -1;
    pid_t w = wait4(child, &status, 0, &waited);
    double waited_time = timeval_seconds(waited.ru_utime) + timeval_seconds(waited.ru_stime);
    struct rusage children;
    getrusage(RUSAGE_CHILDREN, &children);
    double ru_children = timeval_seconds(children.ru_utime) + timeval_seconds(children.ru_stime);
    times(&tms);
    double tms_children = (tms.tms_cutime + tms.tms_cstime) / ticks_per_second;
    double after_stat[4] = {-1, -1, -1, -1};
    proc_stat_times(after_stat);
    double stat_children = after_stat[2] + after_stat[3];
    printf("    after the wait: wait4 rusage %.3f, RUSAGE_CHILDREN %.3f, times %.2f, /proc/self/stat %.2f\n",
            waited_time, ru_children, tms_children, stat_children);
    check(w == child && WIFEXITED(status) && in_range(waited_time, 0.15),
            "wait4's rusage: the child's CPU time, its exited thread included");
    check(in_range(ru_children, 0.15) && agree(ru_children, waited_time),
            "getrusage(RUSAGE_CHILDREN) counts the child once waited for");
    check(in_range(tms_children, 0.15) && agree(tms_children, waited_time),
            "times() tms_cutime + tms_cstime count the child once waited for");
    check(in_range(stat_children, 0.15) && agree(stat_children, waited_time),
            "/proc/self/stat cutime + cstime count the child once waited for");
    check(agree(sigchld_time, waited_time), "the SIGCHLD siginfo and wait4 agree");

    printf("cpu-times: %d failure(s)\n", failures);
    return failures != 0;
}
