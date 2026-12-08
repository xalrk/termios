// Waits with a timeout too large for the clock to add (sleep infinity's
// INT64_MAX seconds) wait, as on Linux, which caps such a deadline: nanosleep,
// clock_nanosleep (relative and absolute), sigtimedwait, futex waits
// (relative and absolute), semtimedop, ppoll and pselect; and timers set so
// far ahead (setitimer, timer_settime, timerfd_settime) do not fire. iSH
// added the timeout to the clock, the sum overflowed, and each ended at once:
// sleep infinity returned, and a loop around it spun.
// Each wait runs in a child process that exits 1 if the wait ends; after 3 s
// every child must still be waiting. sigtimedwait's then takes a SIGUSR1.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/sem.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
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

static const struct timespec huge = {INT64_MAX, 999999999};
static const struct timespec huge_sec = {INT64_MAX, 0};

static int wait_nanosleep(void) {
    return nanosleep(&huge, NULL);
}
static int wait_clock_nanosleep(void) {
    return clock_nanosleep(CLOCK_MONOTONIC, 0, &huge, NULL);
}
static int wait_clock_nanosleep_abs(void) {
    return clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &huge_sec, NULL);
}
static int wait_sigtimedwait(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    // Blocked before the parent may send it (it is blocked in main).
    int sig = sigtimedwait(&set, NULL, &huge);
    return sig == SIGUSR1 ? 0 : 1;
}
// The futex ops used here (linux/futex.h is not in every libc's headers).
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAIT_BITSET_PRIVATE 137
#define FUTEX_BITSET_MATCH_ANY 0xffffffff

static int futex_word;
static int wait_futex(void) {
    // Linux takes a relative timeout up to its cap.
    struct timespec ts = {INT64_MAX / 2, 0};
    return syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0) < 0 ? 1 : 0;
}
static int wait_futex_abs(void) {
    return syscall(SYS_futex, &futex_word, FUTEX_WAIT_BITSET_PRIVATE, 0, &huge_sec, NULL,
            FUTEX_BITSET_MATCH_ANY) < 0 ? 1 : 0;
}
static int sem_id = -1;
static int wait_semtimedop(void) {
    struct sembuf op = {.sem_num = 0, .sem_op = -1, .sem_flg = 0};
    return semtimedop(sem_id, &op, 1, &huge);
}
static int wait_ppoll(void) {
    int fds[2];
    if (pipe(fds) != 0)
        return 2;
    struct pollfd pfd = {.fd = fds[0], .events = POLLIN};
    return ppoll(&pfd, 1, &huge, NULL);
}
static int wait_pselect(void) {
    int fds[2];
    if (pipe(fds) != 0)
        return 2;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fds[0], &set);
    return pselect(fds[0] + 1, &set, NULL, NULL, &huge, NULL);
}

static const struct {
    const char *name;
    int (*wait)(void);
} waits[] = {
    {"nanosleep", wait_nanosleep},
    {"clock_nanosleep", wait_clock_nanosleep},
    {"clock_nanosleep TIMER_ABSTIME", wait_clock_nanosleep_abs},
    {"sigtimedwait", wait_sigtimedwait},
    {"futex FUTEX_WAIT", wait_futex},
    {"futex FUTEX_WAIT_BITSET", wait_futex_abs},
    {"semtimedop", wait_semtimedop},
    {"ppoll", wait_ppoll},
    {"pselect", wait_pselect},
};
#define NWAITS (sizeof(waits) / sizeof(waits[0]))

static volatile sig_atomic_t timer_fired;
static void on_timer(int sig) {
    (void) sig;
    timer_fired++;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigprocmask(SIG_BLOCK, &usr1, NULL);
    sem_id = semget(IPC_PRIVATE, 1, 0600);

    pid_t children[NWAITS + 1];
    for (unsigned i = 0; i < NWAITS; i++) {
        children[i] = fork();
        if (children[i] == 0)
            _exit(waits[i].wait() == 0 ? 0 : 1);
    }
    // The command itself, where the root has one.
    int have_sleep = access("/bin/sleep", X_OK) == 0;
    children[NWAITS] = have_sleep ? fork() : -1;
    if (children[NWAITS] == 0) {
        execl("/bin/sleep", "sleep", "infinity", (char *) NULL);
        _exit(3);
    }

    // Timers set as far ahead.
    struct sigaction sa = {.sa_handler = on_timer};
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = {.it_value = {INT64_MAX / 1000000 / 2, 0}};
    int itimer_err = setitimer(ITIMER_REAL, &it, NULL);
    timer_t posix_timer;
    struct sigevent sev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
    int posix_err = timer_create(CLOCK_MONOTONIC, &sev, &posix_timer);
    if (posix_err == 0) {
        struct itimerspec its = {.it_value = huge};
        posix_err = timer_settime(posix_timer, 0, &its, NULL);
    }
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    int tfd_err = -1;
    if (tfd >= 0) {
        struct itimerspec its = {.it_value = huge};
        tfd_err = timerfd_settime(tfd, 0, &its, NULL);
    }
    int tfd_abs = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
    int tfd_abs_err = -1;
    if (tfd_abs >= 0) {
        struct itimerspec its = {.it_value = huge_sec};
        tfd_abs_err = timerfd_settime(tfd_abs, TFD_TIMER_ABSTIME, &its, NULL);
    }

    sleep_ms(3000);

    char what[128];
    for (unsigned i = 0; i <= NWAITS; i++) {
        const char *name = i < NWAITS ? waits[i].name : "sleep infinity";
        if (children[i] < 0) {
            if (i == NWAITS)
                printf("  skip  %s: no /bin/sleep here\n", name);
            else
                check(0, "fork");
            continue;
        }
        int status = 0;
        pid_t r = waitpid(children[i], &status, WNOHANG);
        snprintf(what, sizeof(what), "%s with a huge timeout is still waiting after 3 s", name);
        check(r == 0, what);
        if (r == 0 && waits[i].wait == wait_sigtimedwait) {
            kill(children[i], SIGUSR1);
            r = waitpid(children[i], &status, 0);
            check(r == children[i] && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                    "sigtimedwait with a huge timeout takes the signal");
            continue;
        }
        if (r == 0) {
            kill(children[i], SIGKILL);
            waitpid(children[i], &status, 0);
        }
    }

    check(itimer_err == 0, "setitimer far ahead");
    check(posix_err == 0, "timer_settime far ahead");
    check(timer_fired == 0, "neither timer fired");
    uint64_t expirations = 0;
    check(tfd_err == 0 && read(tfd, &expirations, sizeof(expirations)) < 0 && errno == EAGAIN,
            "a timerfd set far ahead has not expired");
    check(tfd_abs_err == 0 && read(tfd_abs, &expirations, sizeof(expirations)) < 0 && errno == EAGAIN,
            "a timerfd set to a far absolute time has not expired");
    struct itimerspec cur;
    check(tfd_err == 0 && timerfd_gettime(tfd, &cur) == 0 && cur.it_value.tv_sec > (time_t) 1 << 31,
            "timerfd_gettime shows it far ahead");
    if (sem_id >= 0)
        semctl(sem_id, 0, IPC_RMID);

    printf("huge-timeout: %d failure(s)\n", failures);
    return failures != 0;
}
