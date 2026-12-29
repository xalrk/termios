// pidfd_send_signal(2) signals the process a pidfd names (it was a stub that
// did nothing and returned 0): signal 0 and SIGTERM reach a live child, a
// zombie still takes the call, and after the child is reaped the pidfd
// answers ESRCH. An unknown flag is refused with EINVAL.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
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

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long send_sig(int pidfd, int sig, unsigned flags) {
    return syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, flags);
}

int main(void) {
    alarm(30);
    pid_t pid = fork();
    if (pid == 0) {
        for (;;)
            pause();
    }
    int pidfd = (int) syscall(SYS_pidfd_open, pid, 0);
    check(pidfd >= 0, "pidfd_open");
    check(send_sig(pidfd, 0, 0) == 0, "signal 0 to a live child");
    // Linux 6.9 defines flags 1, 2 and 4; one never defined is refused.
    check(send_sig(pidfd, 0, 1u << 20) < 0 && errno == EINVAL, "an unknown flag is refused with EINVAL");
    check(send_sig(pidfd, SIGTERM, 0) == 0, "SIGTERM through the pidfd");
    // Wait for the child to become a zombie without reaping it.
    siginfo_t info;
    int waited = waitid(P_PID, pid, &info, WEXITED | WNOWAIT);
    check(waited == 0 && info.si_code == CLD_KILLED && info.si_status == SIGTERM, "the child was killed by SIGTERM");
    check(send_sig(pidfd, 0, 0) == 0, "a zombie still takes signal 0");
    int status = 0;
    waitpid(pid, &status, 0);
    check(send_sig(pidfd, 0, 0) < 0 && errno == ESRCH, "after the reap: ESRCH");
    close(pidfd);
    printf("pidfd-signal: %d failure(s)\n", failures);
    return failures != 0;
}
