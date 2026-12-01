// clone3 follows the Linux ABI: every published struct clone_args size is
// accepted, a larger one only with zero trailing bytes, the pidfd word is
// read only with CLONE_PIDFD, and CLONE_PIDFD and CLONE_CLEAR_SIGHAND work.
// Raw system calls, fork-like children only (no CLONE_VM).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#define CLONE_PIDFD_ 0x1000ULL
#define CLONE_THREAD_ 0x10000ULL
#define CLONE_SIGHAND_ 0x800ULL
#define CLONE_VM_ 0x100ULL
#define CLONE_CLEAR_SIGHAND_ 0x100000000ULL
#define CLONE_INTO_CGROUP_ 0x200000000ULL

struct args {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
    uint64_t extra[3];
};

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// clone3 that runs `child` in the child (which must _exit) and returns the
// child's exit status, or -errno when clone3 failed.
static long run(struct args *a, size_t size, int (*child)(void)) {
    fflush(stdout);
    long pid = syscall(SYS_clone3, a, size);
    if (pid < 0)
        return -errno;
    if (pid == 0)
        _exit(child ? child() : 7);
    int status = 0;
    if (waitpid((pid_t) pid, &status, 0) != pid)
        return -1000;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + WTERMSIG(status);
}

static void on_usr1(int sig) { (void) sig; }
static int child_handlers(void) {
    struct sigaction sa;
    sigaction(SIGUSR1, NULL, &sa);
    int dfl = sa.sa_handler == SIG_DFL;
    sigaction(SIGUSR2, NULL, &sa);
    int ign = sa.sa_handler == SIG_IGN;
    return dfl && ign ? 0 : 1;
}

int main(void) {
    struct args a;
    char what[128];

    puts("struct sizes");
    static const size_t ok_sizes[] = {64, 80, 88, 104};
    for (unsigned i = 0; i < sizeof ok_sizes / sizeof *ok_sizes; i++) {
        memset(&a, 0, sizeof a);
        a.exit_signal = SIGCHLD;
        // glibc fills in pidfd even without CLONE_PIDFD: it must be ignored.
        a.pidfd = (uintptr_t) &a.parent_tid;
        long r = run(&a, ok_sizes[i], NULL);
        snprintf(what, sizeof what, "size %zu: child ran (got %ld)", ok_sizes[i], r);
        check(r == 7, what);
    }
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    check(run(&a, 56, NULL) == -EINVAL, "size 56: EINVAL");
    a.extra[0] = 1;
    check(run(&a, sizeof a, NULL) == -E2BIG, "size 112 with a nonzero unknown field: E2BIG");

    puts("argument checks");
    memset(&a, 0, sizeof a);
    a.flags = CLONE_VM_ | CLONE_SIGHAND_ | CLONE_THREAD_;
    a.exit_signal = SIGCHLD;
    check(run(&a, 88, NULL) == -EINVAL, "CLONE_THREAD with an exit signal: EINVAL");
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.stack_size = 65536;
    check(run(&a, 88, NULL) == -EINVAL, "stack size without a stack: EINVAL");
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.flags = 1ULL << 40;
    check(run(&a, 88, NULL) == -EINVAL, "an unknown flag: EINVAL");
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.flags = SIGCHLD;
    check(run(&a, 88, NULL) == -EINVAL, "a signal in the flags: EINVAL");
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.set_tid_size = 1;
    check(run(&a, 88, NULL) == -EINVAL, "set_tid_size without set_tid: EINVAL");
    pid_t want = 4242;
    a.set_tid = (uintptr_t) &want;
    long r = run(&a, 88, NULL);
    snprintf(what, sizeof what, "set_tid as an unprivileged caller: EPERM (got %ld)", r);
    check(r == -EPERM, what);
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.flags = CLONE_INTO_CGROUP_;
    a.cgroup = 1000;
    r = run(&a, 88, NULL);
    snprintf(what, sizeof what, "CLONE_INTO_CGROUP with a descriptor that is no cgroup: EBADF (got %ld)", r);
    check(r == -EBADF, what);

    puts("CLONE_PIDFD");
    memset(&a, 0, sizeof a);
    int pidfd = -1;
    a.flags = CLONE_PIDFD_;
    a.pidfd = (uintptr_t) &pidfd;
    a.exit_signal = SIGCHLD;
    fflush(stdout);
    long pid = syscall(SYS_clone3, &a, 88);
    if (pid == 0) {
        usleep(100 * 1000);
        _exit(5);
    }
    check(pid > 0 && pidfd >= 0, "clone3 returns a pidfd");
    if (pid > 0 && pidfd >= 0) {
        struct pollfd p = { .fd = pidfd, .events = POLLIN };
        check(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN), "the pidfd polls readable once the child exits");
        check((fcntl(pidfd, F_GETFD) & FD_CLOEXEC) != 0, "the pidfd is close-on-exec");
        close(pidfd);
    }
    int status = 0;
    check(pid > 0 && waitpid((pid_t) pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 5,
          "and the child is reaped as usual");

    puts("CLONE_CLEAR_SIGHAND");
    struct sigaction sa = { .sa_handler = on_usr1 };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGUSR2, SIG_IGN);
    memset(&a, 0, sizeof a);
    a.flags = CLONE_CLEAR_SIGHAND_;
    a.exit_signal = SIGCHLD;
    check(run(&a, 88, child_handlers) == 0, "the child has default handlers, ignored signals stay ignored");
    memset(&a, 0, sizeof a);
    a.flags = CLONE_CLEAR_SIGHAND_ | CLONE_SIGHAND_ | CLONE_VM_;
    check(run(&a, 88, NULL) == -EINVAL, "with CLONE_SIGHAND: EINVAL");

    printf("clone3: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
