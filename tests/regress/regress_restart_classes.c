// Which waits restart after a signal, as Linux's restart classes have it.
// A stop and continue runs no handler: poll, ppoll, select, pselect and an
// absolute clock_nanosleep restart (ERESTARTNOHAND, with the time left
// written back to a ppoll or pselect timeout); nanosleep and a relative
// clock_nanosleep go on with the time left (restart_syscall); epoll_wait
// ends with EINTR. After a handler, even one with SA_RESTART, all of them
// end with EINTR, and nanosleep gives the time left. iSH ended every one of
// these with EINTR after a stop, with no handler having run.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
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

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

enum wait_kind { W_NANOSLEEP, W_CLOCK_REL, W_CLOCK_ABS, W_POLL, W_PPOLL, W_SELECT, W_EPOLL };
static const char *names[] = {"nanosleep", "clock_nanosleep", "clock_nanosleep(TIMER_ABSTIME)",
                              "poll", "ppoll", "select", "epoll_wait"};

struct outcome {
    int ret, err;
    double took;
    double left; // nanosleep's remainder, or ppoll's timeout afterwards
};

// A wait of one second.
static struct outcome do_wait(enum wait_kind kind) {
    struct outcome o = {0};
    double start = now_s();
    struct timespec ts = {1, 0}, rem = {0, 0};
    switch (kind) {
        case W_NANOSLEEP:
            o.ret = nanosleep(&ts, &rem);
            o.left = rem.tv_sec + rem.tv_nsec / 1e9;
            break;
        case W_CLOCK_REL:
            o.ret = clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &rem);
            if (o.ret != 0) {
                errno = o.ret;
                o.ret = -1;
            }
            o.left = rem.tv_sec + rem.tv_nsec / 1e9;
            break;
        case W_CLOCK_ABS: {
            struct timespec deadline;
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += 1;
            o.ret = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
            if (o.ret != 0) {
                errno = o.ret;
                o.ret = -1;
            }
            break;
        }
        case W_POLL:
            o.ret = poll(NULL, 0, 1000);
            break;
        case W_PPOLL:
            // The system call itself: the C library may pass a copy.
            o.ret = (int) syscall(SYS_ppoll, NULL, 0, &ts, NULL, 8);
            o.left = ts.tv_sec + ts.tv_nsec / 1e9;
            break;
        case W_SELECT: {
            struct timeval tv = {1, 0};
            o.ret = select(0, NULL, NULL, NULL, &tv);
            break;
        }
        case W_EPOLL: {
            int ep = epoll_create1(0);
            struct epoll_event ev;
            o.ret = epoll_wait(ep, &ev, 1, 1000);
            int e = errno;
            close(ep);
            errno = e;
            break;
        }
    }
    o.err = o.ret < 0 ? errno : 0;
    o.took = now_s() - start;
    return o;
}

static void on_usr1(int sig) {
    (void) sig;
}

// The wait runs in a child: the parent stops and continues it after 200
// ms, or sends it SIGUSR1 (which it handles, with flags), and reads what the
// wait returned.
static struct outcome run(enum wait_kind kind, int handler_flags) {
    int p[2];
    struct outcome o = {.ret = -2};
    if (pipe(p) < 0)
        return o;
    pid_t child = fork();
    if (child == 0) {
        close(p[0]);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_usr1;
        sa.sa_flags = handler_flags;
        sigaction(SIGUSR1, &sa, NULL);
        struct outcome r = do_wait(kind);
        if (write(p[1], &r, sizeof(r)) != sizeof(r))
            _exit(2);
        _exit(0);
    }
    close(p[1]);
    sleep_ms(200);
    if (handler_flags < 0) {
        kill(child, SIGSTOP);
        int status;
        waitpid(child, &status, WUNTRACED);
        sleep_ms(100);
        kill(child, SIGCONT);
    } else {
        kill(child, SIGUSR1);
    }
    if (read(p[0], &o, sizeof(o)) != sizeof(o))
        o.ret = -2;
    close(p[0]);
    waitpid(child, NULL, 0);
    return o;
}

int main(void) {
    alarm(120);
    setvbuf(stdout, NULL, _IONBF, 0);
    char what[200];
    for (int k = W_NANOSLEEP; k <= W_EPOLL; k++) {
        // Stopped and continued: no handler runs.
        struct outcome o = run(k, -1);
        if (k == W_EPOLL) {
            snprintf(what, sizeof(what), "%s, stopped and continued: EINTR (%d, %s, %.2f s)",
                     names[k], o.ret, strerror(o.err), o.took);
            check(o.ret < 0 && o.err == EINTR, what);
        } else {
            snprintf(what, sizeof(what), "%s, stopped and continued: goes on to its end (%d, %s, %.2f s)",
                     names[k], o.ret, o.ret < 0 ? strerror(o.err) : "ok", o.took);
            check(o.ret == 0 && o.took >= 0.95 && o.took < 1.8, what);
        }
        if (k == W_PPOLL) {
            snprintf(what, sizeof(what), "%s: the timeout is written back with the time left (%.3f s)",
                     names[k], o.left);
            check(o.left < 0.01, what);
        }
        // A handler with SA_RESTART: EINTR all the same.
        o = run(k, SA_RESTART);
        snprintf(what, sizeof(what), "%s, a handler with SA_RESTART: EINTR (%d, %s, %.2f s)",
                 names[k], o.ret, o.ret < 0 ? strerror(o.err) : "ok", o.took);
        check(o.ret < 0 && o.err == EINTR && o.took < 0.7, what);
        if (k == W_NANOSLEEP || k == W_CLOCK_REL) {
            snprintf(what, sizeof(what), "%s: the time left is given (%.3f s)", names[k], o.left);
            check(o.left > 0.6 && o.left < 0.85, what);
        }
        if (k == W_PPOLL) {
            snprintf(what, sizeof(what), "%s: and the timeout has the time left (%.3f s)", names[k], o.left);
            check(o.left > 0.6 && o.left < 0.85, what);
        }
    }
    printf("restart-classes: %d failure(s)\n", failures);
    return failures != 0;
}
