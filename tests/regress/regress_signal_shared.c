// A signal sent to a process waits on a queue its threads share, as on
// Linux: while every thread blocks it, each thread's sigpending shows it,
// any thread may take it with sigtimedwait or a signalfd, it is taken once,
// and a thread that unblocks it later runs its handler. A signal sent to one
// thread with tgkill stays with that thread. The guest put a process signal
// on one thread (the leader, when every thread blocked it), so another
// thread's signalfd, sigtimedwait and sigpending never saw it.
//
// Also: SIGCHLD from an exiting child, taken by sigwaitinfo in a thread that
// is not the main one; a child of fork starts with nothing pending; after
// execve the signal is still pending and is handled once unblocked.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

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

static int pending_has(int sig) {
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, sig);
}

static sigset_t one(int sig) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    return set;
}

static int readable(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

// sigtimedwait without waiting: the signal, or -1 with errno.
static int take_now(int sig) {
    sigset_t set = one(sig);
    struct timespec now = {0, 0};
    return sigtimedwait(&set, NULL, &now);
}

static void run_thread(void *(*fn)(void *), void *arg) {
    pthread_t t;
    if (pthread_create(&t, NULL, fn, arg) != 0) {
        check(0, "pthread_create");
        return;
    }
    pthread_join(t, NULL);
}

static volatile int flag;
static volatile pid_t thread_tid;

static void wait_flag(volatile int *v, int value) {
    for (int i = 0; i < 2000 && *v != value; i++)
        nap_ms(5);
}

// 1. Blocked in every thread: seen everywhere, taken once by a signalfd in
// another thread.

static void *pending_seen(void *arg) {
    *(int *) arg = pending_has(SIGUSR1);
    return NULL;
}

struct signalfd_result {
    int readable, read_ok, readable_after;
};

static void *signalfd_take(void *arg) {
    struct signalfd_result *r = arg;
    sigset_t set = one(SIGUSR1);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    r->readable = readable(fd);
    struct signalfd_siginfo info;
    r->read_ok = read(fd, &info, sizeof info) == (ssize_t) sizeof info &&
        info.ssi_signo == SIGUSR1 && info.ssi_code == SI_USER && info.ssi_pid == (uint32_t) getpid();
    r->readable_after = readable(fd);
    close(fd);
    return NULL;
}

static void blocked_everywhere_case(void) {
    kill(getpid(), SIGUSR1);
    check(pending_has(SIGUSR1), "sigpending of the main thread shows a signal sent to the process");
    int seen = 0;
    run_thread(pending_seen, &seen);
    check(seen, "sigpending of another thread shows it too");
    struct signalfd_result r = {0};
    run_thread(signalfd_take, &r);
    check(r.readable, "another thread's signalfd polls readable");
    check(r.read_ok, "and its read returns the signal, from kill() of this process");
    check(!r.readable_after, "the signalfd is not readable after the read");
    check(!pending_has(SIGUSR1), "taken once: no longer pending in the main thread");
    errno = 0;
    check(take_now(SIGUSR1) == -1 && errno == EAGAIN, "the main thread's sigtimedwait finds nothing");
}

// 2. sigtimedwait in another thread, with the signal pending before and sent
// after the wait starts.

static void *timedwait_take(void *arg) {
    sigset_t set = one(SIGUSR1);
    thread_tid = gettid_();
    flag = 1;
    struct timespec limit = {10, 0};
    siginfo_t info;
    int sig = sigtimedwait(&set, &info, &limit);
    *(int *) arg = sig == SIGUSR1 && info.si_code == SI_USER && info.si_pid == getpid();
    return NULL;
}

static void sigtimedwait_case(void) {
    int got = 0;
    kill(getpid(), SIGUSR1);
    flag = 0;
    run_thread(timedwait_take, &got);
    check(got, "another thread's sigtimedwait takes a signal already pending");

    got = 0;
    flag = 0;
    pthread_t t;
    pthread_create(&t, NULL, timedwait_take, &got);
    wait_flag(&flag, 1);
    nap_ms(100);
    kill(getpid(), SIGUSR1);
    pthread_join(t, NULL);
    check(got, "another thread's sigtimedwait takes one sent while it waits");
    check(!pending_has(SIGUSR1), "nothing left pending in the main thread");
    errno = 0;
    check(take_now(SIGUSR1) == -1 && errno == EAGAIN, "nor for its sigtimedwait");
}

// 3. One thread unblocks it later: its handler runs, once, there.

static volatile int usr2_count;
static volatile pid_t usr2_tid;

static void on_usr2(int sig) {
    (void) sig;
    usr2_count++;
    usr2_tid = gettid_();
}

static void *unblock_later(void *arg) {
    nap_ms(100);
    int before = usr2_count;
    sigset_t set = one(SIGUSR2);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    *(int *) arg = before == 0 && usr2_count == 1 && usr2_tid == gettid_();
    return NULL;
}

static void unblock_later_case(void) {
    struct sigaction sa = {.sa_handler = on_usr2};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, NULL);
    sigset_t set = one(SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    kill(getpid(), SIGUSR2);
    int ran_there = 0;
    run_thread(unblock_later, &ran_there);
    check(ran_there, "a thread that unblocks it later runs the handler, at once");
    check(usr2_count == 1, "the handler ran once");
    check(!pending_has(SIGUSR2), "the main thread, still blocking it, has nothing pending");
    errno = 0;
    check(take_now(SIGUSR2) == -1 && errno == EAGAIN, "nor for its sigtimedwait");
}

// 4. tgkill to one thread is not seen by the others.

struct tgkill_result {
    int pending, read_ok;
};

static void *tgkill_target(void *arg) {
    struct tgkill_result *r = arg;
    sigset_t set = one(SIGUSR1);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    thread_tid = gettid_();
    flag = 1;
    wait_flag(&flag, 2);
    r->pending = pending_has(SIGUSR1);
    struct signalfd_siginfo info;
    r->read_ok = read(fd, &info, sizeof info) == (ssize_t) sizeof info &&
        info.ssi_signo == SIGUSR1 && info.ssi_code == SI_TKILL;
    close(fd);
    return NULL;
}

static void tgkill_case(void) {
    struct tgkill_result r = {0};
    flag = 0;
    pthread_t t;
    pthread_create(&t, NULL, tgkill_target, &r);
    wait_flag(&flag, 1);
    syscall(SYS_tgkill, getpid(), thread_tid, SIGUSR1);
    check(!pending_has(SIGUSR1), "tgkill to another thread: not pending in the main thread");
    sigset_t set = one(SIGUSR1);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    check(!readable(fd), "nor readable from the main thread's signalfd");
    close(fd);
    flag = 2;
    pthread_join(t, NULL);
    check(r.pending, "pending in the thread it was sent to");
    check(r.read_ok, "and read there from a signalfd");
}

// 5. SIGCHLD from an exiting child, every thread blocking it, taken with
// sigwaitinfo in a thread that is not the main one.

struct sigchld_result {
    int sig;
    pid_t pid;
};

static void *sigchld_wait(void *arg) {
    struct sigchld_result *r = arg;
    sigset_t set = one(SIGCHLD);
    siginfo_t info;
    flag = 1;
    r->sig = sigwaitinfo(&set, &info);
    r->pid = info.si_pid;
    return NULL;
}

static void sigchld_case(void) {
    sigset_t set = one(SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    struct sigchld_result r = {0};
    flag = 0;
    pthread_t t;
    pthread_create(&t, NULL, sigchld_wait, &r);
    wait_flag(&flag, 1);
    pid_t child = fork();
    if (child == 0)
        _exit(3);
    pthread_join(t, NULL);
    check(r.sig == SIGCHLD && r.pid == child, "SIGCHLD of an exiting child taken by sigwaitinfo in another thread");
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 3,
          "and the child is reaped by the main thread");
    check(!pending_has(SIGCHLD), "SIGCHLD is not pending any more");
}

// 6. fork and execve with a signal pending on the shared queue.

static void *send_and_exit(void *arg) {
    (void) arg;
    kill(getpid(), SIGUSR1);
    return NULL;
}

static volatile int usr1_count;
static void on_usr1(int sig) {
    (void) sig;
    usr1_count++;
}

static void exec_stage(int earlier_failures) {
    failures = earlier_failures;
    check(pending_has(SIGUSR1), "after execve the signal is still pending");
    struct sigaction sa = {.sa_handler = on_usr1};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t set = one(SIGUSR1);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check(usr1_count == 1, "and its handler runs once when it is unblocked");
    check(!pending_has(SIGUSR1), "nothing is left pending");
}

static void fork_exec_case(const char *self) {
    run_thread(send_and_exit, NULL);
    check(pending_has(SIGUSR1), "a signal another thread sent to the process before it exited is pending");
    pid_t child = fork();
    if (child == 0)
        _exit(pending_has(SIGUSR1) ? 1 : 0);
    int status = 0;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a child of fork starts with nothing pending");
    check(pending_has(SIGUSR1), "the parent still has it pending");
    char count[16];
    snprintf(count, sizeof count, "%d", failures);
    char *argv[] = {(char *) self, "exec", count, NULL};
    execve(self, argv, environ);
    check(0, "execve");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(60);
    if (argc == 3 && strcmp(argv[1], "exec") == 0) {
        exec_stage(atoi(argv[2]));
    } else {
        // Every thread blocks SIGUSR1: the threads below inherit the mask.
        sigset_t set = one(SIGUSR1);
        sigprocmask(SIG_BLOCK, &set, NULL);
        blocked_everywhere_case();
        sigtimedwait_case();
        unblock_later_case();
        tgkill_case();
        sigchld_case();
        fork_exec_case(argv[0]);
    }
    printf("signal-shared: %d failure(s)\n", failures);
    return failures != 0;
}
