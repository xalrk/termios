// sigqueue() and pthread_sigqueue() send a value with a signal, through
// rt_sigqueueinfo and rt_tgsigqueueinfo, as on Linux: the siginfo reaches a
// handler (SA_SIGINFO), sigtimedwait and a signalfd read unchanged;
// real-time signals queue in order up to RLIMIT_SIGPENDING (then EAGAIN);
// only the caller's own process may be sent a siginfo that passes for the
// kernel's or for kill()'s; pidfd_send_signal with a siginfo follows the
// same rules. Both calls were stubs in the guest, so sigqueue() failed with
// ENOSYS.
//
// Prints the same lines natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SI_KERNEL
#define SI_KERNEL 0x80
#endif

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

static sigset_t one(int sig) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    return set;
}

static int pending_has(int sig) {
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, sig);
}

static int queue_int(pid_t pid, int sig, int value) {
    union sigval v = {.sival_int = value};
    return sigqueue(pid, sig, v);
}

// A siginfo as sigqueue() makes it, with the given si_code.
static siginfo_t made_info(int sig, int code, int value) {
    siginfo_t info;
    memset(&info, 0, sizeof info);
    info.si_signo = sig;
    info.si_code = code;
    info.si_pid = getpid();
    info.si_uid = getuid();
    info.si_value.sival_int = value;
    return info;
}

static long rt_sigqueueinfo(pid_t pid, int sig, siginfo_t *info) {
    return syscall(SYS_rt_sigqueueinfo, pid, sig, info);
}

static long rt_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig, siginfo_t *info) {
    return syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, info);
}

// 1. To a handler.

static volatile int handler_value, handler_code, handler_pid_ok, handler_runs;
static volatile int values[8];

static void on_info(int sig, siginfo_t *info, void *context) {
    (void) sig;
    (void) context;
    handler_value = info->si_value.sival_int;
    handler_code = info->si_code;
    handler_pid_ok = info->si_pid == getpid() && info->si_uid == getuid();
    if (handler_runs < 8)
        values[handler_runs] = info->si_value.sival_int;
    handler_runs++;
}

static void handler_case(void) {
    struct sigaction sa = {.sa_sigaction = on_info, .sa_flags = SA_SIGINFO};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGRTMIN, &sa, NULL);
    handler_runs = 0;
    check(queue_int(getpid(), SIGUSR1, 42) == 0, "sigqueue() to this process succeeds");
    check(handler_runs == 1 && handler_value == 42, "the SA_SIGINFO handler gets the value");
    check(handler_code == SI_QUEUE && handler_pid_ok, "with si_code SI_QUEUE and the sender's pid and uid");

    // Three instances of a real-time signal, blocked, then unblocked: the
    // handler, which blocks the signal while it runs, sees them in order.
    sigset_t set = one(SIGRTMIN);
    sigprocmask(SIG_BLOCK, &set, NULL);
    for (int i = 1; i <= 3; i++)
        queue_int(getpid(), SIGRTMIN, i * 10);
    handler_runs = 0;
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check(handler_runs == 3, "three queued real-time signals run the handler three times");
    check(values[0] == 10 && values[1] == 20 && values[2] == 30, "in the order they were sent, each with its value");
    signal(SIGUSR1, SIG_DFL);
    signal(SIGRTMIN, SIG_DFL);
}

// 2. To sigtimedwait, and to a signalfd.

static void wait_case(void) {
    int rt = SIGRTMIN + 1;
    sigset_t set = one(rt);
    sigprocmask(SIG_BLOCK, &set, NULL);
    for (int i = 1; i <= 3; i++)
        queue_int(getpid(), rt, 100 + i);
    struct timespec now = {0, 0};
    int ok = 1;
    for (int i = 1; i <= 3; i++) {
        siginfo_t info;
        int sig = sigtimedwait(&set, &info, &now);
        ok &= sig == rt && info.si_code == SI_QUEUE && info.si_value.sival_int == 100 + i &&
            info.si_pid == getpid() && info.si_uid == getuid();
    }
    check(ok, "sigtimedwait takes three queued instances in order, each with its value");
    errno = 0;
    check(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN, "and then finds none");

    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    union sigval v = {.sival_ptr = (void *) (uintptr_t) 0x1234567};
    sigqueue(getpid(), rt, v);
    struct signalfd_siginfo out;
    check(read(fd, &out, sizeof out) == (ssize_t) sizeof out && (int) out.ssi_signo == rt,
          "a signalfd read returns a queued signal");
    check(out.ssi_code == SI_QUEUE && out.ssi_pid == (uint32_t) getpid() && out.ssi_uid == getuid(),
          "with ssi_code SI_QUEUE, ssi_pid and ssi_uid");
    check(out.ssi_int == 0x1234567 && out.ssi_ptr == 0x1234567, "and the value in ssi_int and ssi_ptr");
    close(fd);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

// 3. pthread_sigqueue: rt_tgsigqueueinfo to one thread.

static volatile pid_t thread_tid;
static volatile int stage;

static void *thread_wait(void *arg) {
    int rt = SIGRTMIN + 2;
    sigset_t set = one(rt);
    thread_tid = gettid_();
    stage = 1;
    siginfo_t info;
    struct timespec limit = {10, 0};
    int sig = sigtimedwait(&set, &info, &limit);
    *(int *) arg = sig == rt && info.si_code == SI_QUEUE && info.si_value.sival_int == 77;
    return NULL;
}

static void thread_case(void) {
    int rt = SIGRTMIN + 2;
    sigset_t set = one(rt);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int got = 0;
    stage = 0;
    pthread_t t;
    pthread_create(&t, NULL, thread_wait, &got);
    for (int i = 0; i < 2000 && stage == 0; i++)
        nap_ms(5);
    nap_ms(100);
    // What pthread_sigqueue does (musl has no pthread_sigqueue).
    siginfo_t info = made_info(rt, SI_QUEUE, 77);
    check(rt_tgsigqueueinfo(getpid(), thread_tid, rt, &info) == 0, "rt_tgsigqueueinfo to another thread succeeds");
    check(!pending_has(rt), "the signal is not pending in the sending thread");
    pthread_join(t, NULL);
    check(got, "the thread's sigtimedwait gets it with its value");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

// 4. Who may send which si_code.

static void permission_case(void) {
    sigset_t set = one(SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int sync_pipe[2];
    if (pipe(sync_pipe) != 0)
        check(0, "pipe");
    pid_t child = fork();
    if (child == 0) {
        // Blocks SIGUSR2 (inherited) and waits for one, then reports it.
        siginfo_t info;
        struct timespec limit = {20, 0};
        int sig = sigtimedwait(&set, &info, &limit);
        _exit(sig == SIGUSR2 && info.si_code == SI_QUEUE && info.si_value.sival_int == 5 ? 0 : 1);
    }
    static const struct {
        int code;
        const char *name;
    } forged[] = {
        {SI_USER, "SI_USER"},
        {SI_KERNEL, "SI_KERNEL"},
        {SI_TKILL, "SI_TKILL"},
    };
    char what[128];
    for (unsigned i = 0; i < sizeof forged / sizeof forged[0]; i++) {
        siginfo_t info = made_info(SIGUSR2, forged[i].code, 5);
        errno = 0;
        snprintf(what, sizeof what, "rt_sigqueueinfo with %s to another process fails with EPERM", forged[i].name);
        check(rt_sigqueueinfo(child, SIGUSR2, &info) == -1 && errno == EPERM, what);
    }
    siginfo_t info = made_info(SIGUSR2, SI_QUEUE, 5);
    check(rt_sigqueueinfo(child, SIGUSR2, &info) == 0, "rt_sigqueueinfo with SI_QUEUE to another process succeeds");
    int status = 0;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "and the other process gets it with its value");
    close(sync_pipe[0]);
    close(sync_pipe[1]);

    // To itself, any si_code: here the kernel's.
    info = made_info(SIGUSR2, SI_KERNEL, 6);
    check(rt_sigqueueinfo(getpid(), SIGUSR2, &info) == 0, "rt_sigqueueinfo with SI_KERNEL to the caller itself succeeds");
    siginfo_t got;
    struct timespec now = {0, 0};
    check(sigtimedwait(&set, &got, &now) == SIGUSR2 && got.si_code == SI_KERNEL && got.si_value.sival_int == 6,
          "and arrives as it was made");

    // si_signo is the call's signal, whatever the siginfo says.
    info = made_info(SIGUSR1, SI_QUEUE, 8);
    rt_sigqueueinfo(getpid(), SIGUSR2, &info);
    check(sigtimedwait(&set, &got, &now) == SIGUSR2 && got.si_signo == SIGUSR2 && got.si_value.sival_int == 8,
          "si_signo is set to the signal sent");

    errno = 0;
    check(rt_sigqueueinfo(getpid(), SIGUSR2, (siginfo_t *) 8) == -1 && errno == EFAULT,
          "an unreadable siginfo fails with EFAULT");
    errno = 0;
    info = made_info(SIGUSR2, SI_QUEUE, 0);
    check(rt_tgsigqueueinfo(getpid(), 0, SIGUSR2, &info) == -1 && errno == EINVAL,
          "rt_tgsigqueueinfo to thread 0 fails with EINVAL");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

// 5. The real-time queue limit.

static void limit_case(void) {
    struct rlimit old, limit = {64, 64};
    getrlimit(RLIMIT_SIGPENDING, &old);
    check(setrlimit(RLIMIT_SIGPENDING, &limit) == 0, "RLIMIT_SIGPENDING lowered to 64");
    int rt = SIGRTMIN + 3;
    sigset_t set = one(rt);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int sent = 0, err = 0;
    for (int i = 0; i <= 64; i++) {
        errno = 0;
        if (queue_int(getpid(), rt, i) != 0) {
            err = errno;
            break;
        }
        sent++;
    }
    // Linux counts the signals queued for the whole user, the guest those of
    // the process: at most 64 natively, exactly 64 in the guest.
    check(sent > 0 && sent <= 64, "sigqueue() queues up to the limit");
    check(err == EAGAIN, "and then fails with EAGAIN");
    struct timespec now = {0, 0};
    siginfo_t info;
    int taken = 0, in_order = 1;
    while (sigtimedwait(&set, &info, &now) == rt) {
        in_order &= info.si_value.sival_int == taken;
        taken++;
    }
    check(taken == sent && in_order, "every queued instance is taken, in order");
    check(queue_int(getpid(), rt, 0) == 0, "sigqueue() queues again once they are taken");
    sigtimedwait(&set, NULL, &now);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    setrlimit(RLIMIT_SIGPENDING, &old);
}

// 6. pidfd_send_signal with a siginfo.

static void pidfd_case(void) {
    sigset_t set = one(SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int self = (int) syscall(SYS_pidfd_open, getpid(), 0);
    check(self >= 0, "pidfd_open of this process");
    siginfo_t info = made_info(SIGUSR1, SI_QUEUE, 9);
    check(syscall(SYS_pidfd_send_signal, self, SIGUSR1, &info, 0) == 0, "pidfd_send_signal with a siginfo succeeds");
    siginfo_t got;
    struct timespec now = {0, 0};
    check(sigtimedwait(&set, &got, &now) == SIGUSR1 && got.si_code == SI_QUEUE && got.si_value.sival_int == 9,
          "and the siginfo arrives unchanged");
    info = made_info(SIGUSR2, SI_QUEUE, 9);
    errno = 0;
    check(syscall(SYS_pidfd_send_signal, self, SIGUSR1, &info, 0) == -1 && errno == EINVAL,
          "a siginfo for another signal fails with EINVAL");
    info = made_info(SIGUSR1, SI_KERNEL, 10);
    check(syscall(SYS_pidfd_send_signal, self, SIGUSR1, &info, 0) == 0,
          "SI_KERNEL to the caller itself succeeds");
    check(sigtimedwait(&set, &got, &now) == SIGUSR1 && got.si_code == SI_KERNEL, "and arrives as it was made");
    close(self);

    pid_t child = fork();
    if (child == 0) {
        nap_ms(2000);
        _exit(0);
    }
    int fd = (int) syscall(SYS_pidfd_open, child, 0);
    info = made_info(SIGUSR1, SI_USER, 11);
    errno = 0;
    check(syscall(SYS_pidfd_send_signal, fd, SIGUSR1, &info, 0) == -1 && errno == EPERM,
          "SI_USER through the pidfd of another process fails with EPERM");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    close(fd);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // Ends by itself whatever happens.
    alarm(60);
    handler_case();
    wait_case();
    thread_case();
    permission_case();
    limit_case();
    pidfd_case();
    printf("sigqueue: %d failure(s)\n", failures);
    return failures != 0;
}
