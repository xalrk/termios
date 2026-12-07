// CPU-time clocks. CLOCK_THREAD_CPUTIME_ID is the calling thread's time and
// CLOCK_PROCESS_CPUTIME_ID the whole process's, threads that exited
// included; clock_getres answers for both, and for the clocks
// clock_getcpuclockid and pthread_getcpuclockid make. getitimer reads the
// time left on an alarm. iSH had no thread clock (EINVAL, which aborts the
// Dart VM), gave one thread's user time as the process's, refused
// clock_getres for CPU clocks (so clock_getcpuclockid failed), and getitimer
// did nothing; alarm() after an alarm had fired gave a huge number.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double now(clockid_t clock) {
    struct timespec ts = {0, 0};
    if (clock_gettime(clock, &ts) != 0)
        return -1;
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Busy for ms milliseconds of wall time.
static volatile unsigned long sink;
static void spin_ms(int ms) {
    double end = now(CLOCK_MONOTONIC) + ms / 1000.0;
    while (now(CLOCK_MONOTONIC) < end) {
        for (int i = 0; i < 10000; i++)
            sink += i;
    }
}

static double thread_time;
static void *spinner(void *arg) {
    spin_ms(*(int *) arg);
    thread_time = now(CLOCK_THREAD_CPUTIME_ID);
    return NULL;
}

static int other_ready, other_stop;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static void *busy_then_wait(void *arg) {
    (void) arg;
    spin_ms(150);
    pthread_mutex_lock(&lock);
    other_ready = 1;
    pthread_cond_broadcast(&cond);
    while (!other_stop)
        pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static volatile sig_atomic_t alarms;
static void on_alarm(int sig) {
    (void) sig;
    alarms++;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);

    struct timespec res;
    check(clock_getres(CLOCK_THREAD_CPUTIME_ID, &res) == 0 && res.tv_sec == 0 && res.tv_nsec > 0,
            "clock_getres(CLOCK_THREAD_CPUTIME_ID)");
    check(clock_getres(CLOCK_PROCESS_CPUTIME_ID, &res) == 0 && res.tv_sec == 0 && res.tv_nsec > 0,
            "clock_getres(CLOCK_PROCESS_CPUTIME_ID)");

    double t0 = now(CLOCK_THREAD_CPUTIME_ID);
    spin_ms(100);
    double t1 = now(CLOCK_THREAD_CPUTIME_ID);
    printf("    thread clock: %.3f -> %.3f\n", t0, t1);
    check(t0 >= 0 && t1 - t0 > 0.03 && t1 - t0 < 1.0, "the thread clock counts the thread's own work");

    // Another thread works 300 ms and exits; the process clock counts it.
    double p0 = now(CLOCK_PROCESS_CPUTIME_ID);
    double self0 = now(CLOCK_THREAD_CPUTIME_ID);
    pthread_t t;
    int ms = 300;
    pthread_create(&t, NULL, spinner, &ms);
    pthread_join(t, NULL);
    double p1 = now(CLOCK_PROCESS_CPUTIME_ID);
    double self1 = now(CLOCK_THREAD_CPUTIME_ID);
    printf("    process clock: %.3f -> %.3f; this thread %.3f -> %.3f; the other thread %.3f\n",
            p0, p1, self0, self1, thread_time);
    check(thread_time > 0.1, "a new thread's clock counts its own work");
    check(self1 - self0 < 0.1, "the thread clock does not count another thread's work");
    check(p1 - p0 > 0.1, "the process clock counts a thread that exited");
    check(p1 >= self1, "the process clock is at least the thread clock");

    // A thread that is still running: the process clock counts it too, and
    // its clock is readable through pthread_getcpuclockid.
    other_ready = other_stop = 0;
    pthread_create(&t, NULL, busy_then_wait, NULL);
    pthread_mutex_lock(&lock);
    while (!other_ready)
        pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    double p2 = now(CLOCK_PROCESS_CPUTIME_ID);
    clockid_t other_clock;
    int got_clock = pthread_getcpuclockid(t, &other_clock) == 0;
    double other = got_clock ? now(other_clock) : -1;
    printf("    process clock %.3f, the waiting thread %.3f\n", p2, other);
    check(p2 - p1 > 0.08, "the process clock counts a live thread's work");
    check(got_clock && other > 0.08 && other < 5, "pthread_getcpuclockid gives a live thread's clock");
    pthread_mutex_lock(&lock);
    other_stop = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(t, NULL);

    clockid_t proc_clock;
    check(clock_getcpuclockid(0, &proc_clock) == 0 && now(proc_clock) >= p2,
            "clock_getcpuclockid(0) gives the process clock");
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return 2;
    pid_t child = fork();
    if (child == 0) {
        // A new process starts at no CPU time.
        double c = now(CLOCK_PROCESS_CPUTIME_ID);
        char ok = c >= 0 && c < 0.5 ? 'y' : 'n';
        if (write(pipefd[1], &ok, 1) != 1)
            _exit(3);
        spin_ms(200);
        pause();
        _exit(0);
    }
    char child_ok = 0;
    if (read(pipefd[0], &child_ok, 1) != 1)
        child_ok = 0;
    check(child_ok == 'y', "a child's process clock starts near zero, not at the parent's");
    clockid_t child_clock;
    int got_child = clock_getcpuclockid(child, &child_clock) == 0;
    struct timespec sleep = {0, 300000000};
    nanosleep(&sleep, NULL);
    double c = got_child ? now(child_clock) : -1;
    printf("    the child's process clock: %.3f\n", c);
    check(got_child && c > 0.1, "clock_getcpuclockid(child) reads another process's time");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    clockid_t gone;
    check(clock_getcpuclockid(child, &gone) != 0, "clock_getcpuclockid of a reaped process fails");
    struct timespec ts;
    check(clock_gettime((clockid_t) ((~(clockid_t) 999999 << 3) | 2), &ts) < 0 && errno == EINVAL,
            "a CPU clock of no process: EINVAL");

    // getitimer and alarm's return value.
    struct sigaction sa = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = {.it_value = {5, 0}, .it_interval = {1, 0}}, got;
    check(setitimer(ITIMER_REAL, &it, NULL) == 0, "setitimer(ITIMER_REAL)");
    check(getitimer(ITIMER_REAL, &got) == 0 && got.it_value.tv_sec >= 4 && got.it_value.tv_sec <= 5 &&
            got.it_interval.tv_sec == 1, "getitimer(ITIMER_REAL) gives the time left and the interval");
    alarm(0);
    check(getitimer(ITIMER_REAL, &got) == 0 && got.it_value.tv_sec == 0 && got.it_value.tv_usec == 0,
            "getitimer after alarm(0) gives no time left");
    alarm(1);
    while (alarms == 0)
        pause();
    struct timespec later = {1, 600000000};
    nanosleep(&later, NULL);
    unsigned left = alarm(0);
    printf("    alarm(0) 1.6 s after the alarm fired: %u\n", left);
    check(left == 0, "alarm(0) well after the alarm fired gives 0");
    check(getitimer(ITIMER_VIRTUAL, &got) == 0 && got.it_value.tv_sec == 0, "getitimer(ITIMER_VIRTUAL)");
    struct itimerval off = {{0, 0}, {0, 0}};
    check(setitimer(ITIMER_PROF, &off, NULL) == 0, "setitimer(ITIMER_PROF) to off");
    check(getitimer(7, &got) < 0 && errno == EINVAL, "getitimer of no such timer: EINVAL");

    printf("cpu-clocks: %d failure(s)\n", failures);
    return failures != 0;
}
