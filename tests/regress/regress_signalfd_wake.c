// A signalfd is readable while one of its signals is pending, for poll,
// select and epoll, as on Linux, whatever the signal's action: a blocked
// signal is queued even when its action ignores it. PostgreSQL's latch
// blocks SIGURG (ignored by default), puts a signalfd for it in an epoll
// set and sends itself SIGURG; the guest dropped the signal as ignored and
// epoll_wait slept on.
//
// Each case below is checked with poll, select and epoll_wait: at once
// (timeout 0) and while waiting (a 20 s timeout, the signal sent 100 ms
// into the wait), with the signal sent to the process (kill) or to the
// waiting thread (tgkill), from another process, another thread or itself.
// After the read the descriptor is not readable any more (level-triggered).
// A signalfd inherited across fork reads the child's own signals. The race
// case sends the signal at the moment the wait starts, many times: a wait
// that misses the wake-up and runs into the guest's 1 s re-check counts as
// a failure.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static pid_t self_pid, main_tid;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void fail(const char *fmt, const char *what, const char *how) {
    printf("FAIL ");
    printf(fmt, what, how);
    printf("\n");
    failures++;
}

enum waiter { W_POLL, W_SELECT, W_EPOLL };
static const char *waiter_name[] = {"poll", "select", "epoll_wait"};

// 1 when fd is readable within timeout_ms, 0 when not, -errno on error.
static int wait_readable(enum waiter w, int fd, int epfd, int timeout_ms) {
    int r;
    switch (w) {
    case W_POLL: {
        struct pollfd p = {fd, POLLIN, 0};
        r = poll(&p, 1, timeout_ms);
        if (r < 0)
            return -errno;
        return r == 1 && (p.revents & POLLIN);
    }
    case W_SELECT: {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        r = select(fd + 1, &set, NULL, NULL, &tv);
        if (r < 0)
            return -errno;
        return r == 1 && FD_ISSET(fd, &set);
    }
    case W_EPOLL: {
        struct epoll_event e;
        r = epoll_wait(epfd, &e, 1, timeout_ms);
        if (r < 0)
            return -errno;
        return r == 1 && (e.events & EPOLLIN) && e.data.fd == fd;
    }
    }
    return -EINVAL;
}

// Reads one signal; returns its number or -1.
static int read_signal(int fd, struct signalfd_siginfo *out) {
    struct signalfd_siginfo info;
    ssize_t n = read(fd, &info, sizeof info);
    if (n != (ssize_t) sizeof info)
        return -1;
    if (out)
        *out = info;
    return (int) info.ssi_signo;
}

static int new_epoll(int fd) {
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = fd};
    epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e);
    return epfd;
}

// Not readable now, for every waiter.
static void expect_quiet(const char *what, int fd, int epfd) {
    for (enum waiter w = W_POLL; w <= W_EPOLL; w++) {
        int r = wait_readable(w, fd, epfd, 0);
        if (r != 0) {
            char how[64];
            snprintf(how, sizeof how, "%s says %d with nothing pending", waiter_name[w], r);
            fail("%s: %s", what, how);
        }
    }
}

// Readable now, for every waiter; then read, then quiet.
static void expect_ready_now(const char *what, int fd, int epfd, int sig, int code) {
    for (enum waiter w = W_POLL; w <= W_EPOLL; w++) {
        int r = wait_readable(w, fd, epfd, 0);
        if (r != 1) {
            char how[64];
            snprintf(how, sizeof how, "%s says %d with the signal pending", waiter_name[w], r);
            fail("%s: %s", what, how);
        }
    }
    struct signalfd_siginfo info;
    int got = read_signal(fd, &info);
    if (got != sig || (code != 0 && info.ssi_code != code)) {
        char how[64];
        snprintf(how, sizeof how, "read signal %d code %d", got, got < 0 ? 0 : info.ssi_code);
        fail("%s: %s", what, how);
    }
    expect_quiet(what, fd, epfd);
}

// Senders, 100 ms after they start.
struct send { pid_t pid; pid_t tid; int sig; long delay_ms; };

static void do_send(const struct send *s) {
    if (s->delay_ms)
        sleep_ms(s->delay_ms);
    if (s->tid)
        syscall(SYS_tgkill, s->pid, s->tid, s->sig);
    else
        kill(s->pid, s->sig);
}

static void *send_thread(void *arg) {
    do_send(arg);
    return NULL;
}

// The signal from another process, another thread, while each waiter waits.
static void expect_woken(const char *what, int fd, int epfd, int sig, int thread_directed) {
    for (enum waiter w = W_POLL; w <= W_EPOLL; w++) {
        for (int from_thread = 0; from_thread <= 1; from_thread++) {
            struct send s = {self_pid, thread_directed ? main_tid : 0, sig, 100};
            pthread_t t;
            pid_t child = -1;
            if (from_thread) {
                pthread_create(&t, NULL, send_thread, &s);
            } else {
                child = fork();
                if (child == 0) {
                    do_send(&s);
                    _exit(0);
                }
            }
            long t0 = now_ms();
            int r = wait_readable(w, fd, epfd, 20000);
            long took = now_ms() - t0;
            if (from_thread)
                pthread_join(t, NULL);
            else
                while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
            char how[96];
            snprintf(how, sizeof how, "%s from another %s: %d after %ld ms", waiter_name[w],
                     from_thread ? "thread" : "process", r, took);
            if (r != 1 || took >= 10000)
                fail("%s: %s", what, how);
            if (read_signal(fd, NULL) != sig)
                fail("%s: %s, then no signal to read", what, how);
            expect_quiet(what, fd, epfd);
        }
    }
}

// The race: the sender goes the moment the waiter starts to wait.
static int race_pipe[2];
static void *race_thread(void *arg) {
    int sig = *(int *) arg;
    char c;
    while (read(race_pipe[0], &c, 1) == 1) {
        if (c == 'q')
            break;
        if (c == 'p')
            kill(self_pid, sig);
        else
            syscall(SYS_tgkill, self_pid, main_tid, sig);
    }
    return NULL;
}

static void race(int fd, int epfd, int sig, int rounds) {
    pthread_t t;
    pipe(race_pipe);
    pthread_create(&t, NULL, race_thread, &sig);
    int slow = 0, missed = 0;
    for (int i = 0; i < rounds; i++) {
        enum waiter w = (enum waiter) (i % 3);
        char c = (i / 3) % 2 ? 'p' : 't';
        write(race_pipe[1], &c, 1);
        long t0 = now_ms();
        int r = wait_readable(w, fd, epfd, 20000);
        long took = now_ms() - t0;
        if (r != 1)
            missed++;
        else if (took >= 800)
            slow++;
        if (read_signal(fd, NULL) != sig)
            missed++;
    }
    write(race_pipe[1], "q", 1);
    pthread_join(t, NULL);
    close(race_pipe[0]);
    close(race_pipe[1]);
    if (missed || slow) {
        char how[96];
        snprintf(how, sizeof how, "%d of %d waits missed the signal, %d took 800 ms or more",
                 missed, rounds, slow);
        fail("%s: %s", "race", how);
    }
}

// A signalfd inherited across fork reads the child's signals.
static void inherited(int fd, int sig) {
    int ready[2];
    pipe(ready);
    pid_t child = fork();
    if (child == 0) {
        close(ready[0]);
        int epfd = new_epoll(fd);
        write(ready[1], "r", 1);
        int r = wait_readable(W_EPOLL, fd, epfd, 20000);
        int got = read_signal(fd, NULL);
        int quiet = wait_readable(W_POLL, fd, epfd, 0);
        _exit(r == 1 && got == sig && quiet == 0 ? 0 : 1);
    }
    close(ready[1]);
    char c;
    read(ready[0], &c, 1);
    close(ready[0]);
    sleep_ms(100);
    kill(child, sig);
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        fail("%s: %s", "inherited across fork", "the child did not read its signal");
}

int main(void) {
    alarm(300);
    self_pid = getpid();
    main_tid = (pid_t) syscall(SYS_gettid);

    // SIGURG: ignored by default, as in PostgreSQL's latch.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGURG);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd < 0) {
        perror("signalfd");
        return 2;
    }
    int epfd = new_epoll(fd);

    expect_quiet("SIGURG none", fd, epfd);
    kill(self_pid, SIGURG);
    expect_ready_now("SIGURG kill self", fd, epfd, SIGURG, SI_USER);
    syscall(SYS_tgkill, self_pid, main_tid, SIGURG);
    expect_ready_now("SIGURG tgkill self", fd, epfd, SIGURG, SI_TKILL);
    expect_woken("SIGURG to the process", fd, epfd, SIGURG, 0);
    expect_woken("SIGURG to the thread", fd, epfd, SIGURG, 1);
    race(fd, epfd, SIGURG, 300);
    inherited(fd, SIGURG);

    // Unblocked while its action ignores it, a pending signal is gone.
    kill(self_pid, SIGURG);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    sigprocmask(SIG_BLOCK, &set, NULL);
    sigset_t pending;
    sigpending(&pending);
    if (sigismember(&pending, SIGURG))
        fail("%s: %s", "SIGURG unblocked", "still pending after it was unblocked");
    expect_quiet("SIGURG unblocked", fd, epfd);
    close(epfd);
    close(fd);

    // SIG_IGN set explicitly: a blocked signal is queued all the same.
    signal(SIGUSR2, SIG_IGN);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    epfd = new_epoll(fd);
    kill(self_pid, SIGUSR2);
    sigpending(&pending);
    if (!sigismember(&pending, SIGUSR2))
        fail("%s: %s", "SIGUSR2 ignored", "a blocked signal was not pending");
    expect_ready_now("SIGUSR2 ignored", fd, epfd, SIGUSR2, SI_USER);
    close(epfd);
    close(fd);

    // SIGCHLD with its default action, from a child that exits.
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    epfd = new_epoll(fd);
    for (enum waiter w = W_POLL; w <= W_EPOLL; w++) {
        pid_t child = fork();
        if (child == 0) {
            sleep_ms(100);
            _exit(0);
        }
        int r = wait_readable(w, fd, epfd, 20000);
        struct signalfd_siginfo info;
        int got = read_signal(fd, &info);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        if (r != 1 || got != SIGCHLD || (pid_t) info.ssi_pid != child) {
            char how[96];
            snprintf(how, sizeof how, "%s says %d, read signal %d", waiter_name[w], r, got);
            fail("%s: %s", "SIGCHLD from an exiting child", how);
        }
        expect_quiet("SIGCHLD read", fd, epfd);
    }
    close(epfd);
    close(fd);

    printf("signalfd-wake: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
