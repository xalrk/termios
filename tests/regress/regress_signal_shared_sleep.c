// A signal sent to the process ends an interruptible sleep (nanosleep, read
// on a pipe, epoll_wait, read on a signalfd for another signal) in a thread
// that does not block it, once, with EINTR after its handler ran there; a
// thread that blocks it sleeps on, as on Linux. A blocking signalfd read
// used to spin instead while a signal its thread does not block was
// pending.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static pid_t gettid_(void) {
    return (pid_t) syscall(SYS_gettid);
}

static void nap_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        continue;
}

static volatile int handled;
static volatile pid_t handled_tid;

static void on_usr1(int sig) {
    (void) sig;
    handled++;
    handled_tid = gettid_();
}

enum kind { NANOSLEEP, PIPE_READ, EPOLL_WAIT, SIGNALFD_READ };
static const char *const kind_name[] = {"nanosleep", "read on a pipe", "epoll_wait", "read on a signalfd"};

struct sleeper {
    enum kind kind;
    int unblock;
    long ms; // how long the sleep may last; a read waits for its pipe
    int pipe[2];
    volatile int ready;
    pid_t tid;
    int result, err;
};

static void *sleep_thread(void *arg) {
    struct sleeper *s = arg;
    s->tid = gettid_();
    if (s->unblock) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    }
    int epfd = -1, sfd = -1;
    if (s->kind == SIGNALFD_READ) {
        sigset_t usr2;
        sigemptyset(&usr2);
        sigaddset(&usr2, SIGUSR2);
        sfd = signalfd(-1, &usr2, SFD_CLOEXEC);
    }
    if (s->kind == EPOLL_WAIT) {
        epfd = epoll_create1(EPOLL_CLOEXEC);
        struct epoll_event ev = {.events = EPOLLIN};
        epoll_ctl(epfd, EPOLL_CTL_ADD, s->pipe[0], &ev);
    }
    s->ready = 1;
    errno = 0;
    char byte;
    struct epoll_event out;
    struct signalfd_siginfo info;
    struct timespec ts = {s->ms / 1000, (s->ms % 1000) * 1000000};
    switch (s->kind) {
        case NANOSLEEP: s->result = nanosleep(&ts, NULL); break;
        case PIPE_READ: s->result = (int) read(s->pipe[0], &byte, 1); break;
        case EPOLL_WAIT: s->result = epoll_wait(epfd, &out, 1, (int) s->ms); break;
        case SIGNALFD_READ: s->result = (int) read(sfd, &info, sizeof info); break;
    }
    s->err = errno;
    if (epfd >= 0)
        close(epfd);
    if (sfd >= 0)
        close(sfd);
    return NULL;
}

static void start(struct sleeper *s, pthread_t *t) {
    if (pipe(s->pipe) != 0)
        check(0, "pipe");
    s->ready = 0;
    pthread_create(t, NULL, sleep_thread, s);
    for (int i = 0; i < 2000 && !s->ready; i++)
        nap_ms(5);
}

static void sleep_case(enum kind kind) {
    char what[160];
    handled = 0;
    handled_tid = 0;
    // The thread that takes it sleeps for long; the one that blocks it for
    // a bounded time (its read ends when the pipe gets a byte).
    struct sleeper taker = {.kind = kind, .unblock = 1, .ms = 20000};
    struct sleeper blocker = {.kind = kind, .unblock = 0, .ms = 1500};
    pthread_t t_taker, t_blocker;
    start(&blocker, &t_blocker);
    start(&taker, &t_taker);
    // Both are asleep by now.
    nap_ms(300);
    kill(getpid(), SIGUSR1);
    pthread_join(t_taker, NULL);
    snprintf(what, sizeof what, "%s in the thread that does not block it ends with EINTR", kind_name[kind]);
    check(taker.result == -1 && taker.err == EINTR, what);
    snprintf(what, sizeof what, "%s: the handler ran once, in that thread", kind_name[kind]);
    check(handled == 1 && handled_tid == taker.tid, what);
    if (kind == PIPE_READ) {
        nap_ms(200);
        if (write(blocker.pipe[1], "x", 1) != 1)
            check(0, "write");
    }
    // The blocker's signalfd read ends with the signal it reads.
    if (kind == SIGNALFD_READ) {
        nap_ms(200);
        kill(getpid(), SIGUSR2);
    }
    pthread_join(t_blocker, NULL);
    snprintf(what, sizeof what, "%s in a thread that blocks it runs to its end", kind_name[kind]);
    int expected = kind == PIPE_READ ? 1 : kind == SIGNALFD_READ ? (int) sizeof(struct signalfd_siginfo) : 0;
    check(blocker.result == expected, what);
    snprintf(what, sizeof what, "%s: no second handler run", kind_name[kind]);
    check(handled == 1, what);
    sigset_t pending;
    sigpending(&pending);
    snprintf(what, sizeof what, "%s: nothing left pending", kind_name[kind]);
    check(!sigismember(&pending, SIGUSR1) && !sigismember(&pending, SIGUSR2), what);
    for (int i = 0; i < 2; i++) {
        close(taker.pipe[i]);
        close(blocker.pipe[i]);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(90);
    // No SA_RESTART: the read and the waits end with EINTR.
    struct sigaction sa = {.sa_handler = on_usr1};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    sleep_case(NANOSLEEP);
    sleep_case(PIPE_READ);
    sleep_case(EPOLL_WAIT);
    sleep_case(SIGNALFD_READ);
    printf("signal-shared-sleep: %d failure(s)\n", failures);
    return failures != 0;
}
