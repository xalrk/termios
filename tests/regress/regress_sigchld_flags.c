// What the parent's SIGCHLD action changes, as on Linux.
//   SA_NOCLDSTOP: no SIGCHLD for a child's stop or continue, one for its
//   exit; waits still see the stop. iSH sent one for the stop.
//   Without it: CLD_STOPPED, then CLD_CONTINUED, then CLD_EXITED, and a
//   wait with WCONTINUED reports the continue once. iSH sent no
//   CLD_CONTINUED and never reported a continue.
//   SIGCHLD ignored, or SA_NOCLDWAIT: a child that ends is gone at once (no
//   zombie), and wait() ends with ECHILD; with SA_NOCLDWAIT the handler
//   still runs. iSH kept every such child as a zombie.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// The SIGCHLD that comes within ms, its si_code; 0 for none.
static int take_chld(long ms) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    siginfo_t info;
    if (sigtimedwait(&set, &info, &ts) < 0)
        return 0;
    return info.si_code;
}

static void set_chld(void (*handler)(int), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = flags;
    sigaction(SIGCHLD, &sa, NULL);
}

static void ignore(int sig) {
    (void) sig;
}

static volatile sig_atomic_t handled;
static void count(int sig) {
    (void) sig;
    handled++;
}

// A child that stops itself, is continued, then exits with 3 once the
// parent writes to it.
static pid_t stopping_child(int *go) {
    int p[2];
    if (pipe(p) < 0)
        exit(2);
    pid_t pid = fork();
    if (pid == 0) {
        close(p[1]);
        raise(SIGSTOP);
        char c;
        while (read(p[0], &c, 1) < 0 && errno == EINTR) {}
        _exit(3);
    }
    close(p[0]);
    *go = p[1];
    return pid;
}

static void stop_continue_exit(int flags, const char *name) {
    char what[160];
    set_chld(ignore, flags);
    int go;
    pid_t pid = stopping_child(&go);
    int status = 0;
    pid_t got = waitpid(pid, &status, WUNTRACED);
    snprintf(what, sizeof(what), "%s: waitpid(WUNTRACED) sees the stop", name);
    check(got == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, what);
    int code = take_chld(flags & SA_NOCLDSTOP ? 300 : 5000);
    snprintf(what, sizeof(what), "%s: SIGCHLD for the stop (code %d)", name, code);
    check(code == (flags & SA_NOCLDSTOP ? 0 : CLD_STOPPED), what);

    kill(pid, SIGCONT);
    status = 0;
    got = waitpid(pid, &status, WCONTINUED);
    snprintf(what, sizeof(what), "%s: waitpid(WCONTINUED) sees the continue", name);
    check(got == pid && WIFCONTINUED(status), what);
    got = waitpid(pid, &status, WCONTINUED | WNOHANG);
    snprintf(what, sizeof(what), "%s: and only once (%d)", name, (int) got);
    check(got == 0, what);
    code = take_chld(flags & SA_NOCLDSTOP ? 300 : 5000);
    snprintf(what, sizeof(what), "%s: SIGCHLD for the continue (code %d)", name, code);
    check(code == (flags & SA_NOCLDSTOP ? 0 : CLD_CONTINUED), what);

    if (write(go, "x", 1) != 1)
        exit(2);
    close(go);
    code = take_chld(5000);
    snprintf(what, sizeof(what), "%s: SIGCHLD for the exit (code %d)", name, code);
    check(code == CLD_EXITED, what);
    status = 0;
    got = waitpid(pid, &status, 0);
    snprintf(what, sizeof(what), "%s: the exit status", name);
    check(got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 3, what);
}

// waitid with WCONTINUED gives CLD_CONTINUED and SIGCONT.
static void waitid_continued(void) {
    set_chld(ignore, 0);
    int go;
    pid_t pid = stopping_child(&go);
    int status;
    waitpid(pid, &status, WUNTRACED);
    take_chld(5000);
    kill(pid, SIGCONT);
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    int r = waitid(P_PID, pid, &info, WCONTINUED);
    check(r == 0 && info.si_pid == pid && info.si_code == CLD_CONTINUED && info.si_status == SIGCONT,
          "waitid(WCONTINUED): CLD_CONTINUED with SIGCONT");
    take_chld(5000);
    if (write(go, "x", 1) != 1)
        exit(2);
    close(go);
    waitpid(pid, &status, 0);
    take_chld(5000);
}

// Children that end while the parent waits: none is left, and wait() ends
// with ECHILD once they are gone.
static void no_zombies(void (*handler)(int), int flags, const char *name) {
    char what[160];
    handled = 0;
    set_chld(handler, flags);
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    // The handler, if any, may run.
    sigprocmask(SIG_UNBLOCK, &set, &old);
    pid_t pids[3];
    for (int i = 0; i < 3; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            sleep_ms(50 * (i + 1));
            _exit(0);
        }
    }
    int status;
    pid_t got;
    while ((got = wait(&status)) < 0 && errno == EINTR) {}
    int err = errno;
    snprintf(what, sizeof(what), "%s: wait() gives ECHILD (%d, %s)", name, (int) got,
             got < 0 ? strerror(err) : "a child");
    check(got < 0 && err == ECHILD, what);
    int left = 0;
    for (int i = 0; i < 3; i++) {
        if (kill(pids[i], 0) == 0)
            left++;
    }
    snprintf(what, sizeof(what), "%s: no child is left (%d)", name, left);
    check(left == 0, what);
    if (handler == count) {
        sleep_ms(100);
        snprintf(what, sizeof(what), "%s: the handler ran (%d)", name, (int) handled);
        check(handled >= 1, what);
    }
    // One that ended before the wait: gone too.
    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    sleep_ms(300);
    got = waitpid(pid, &status, WNOHANG);
    err = errno;
    snprintf(what, sizeof(what), "%s: a child that ended before is gone (%d)", name, (int) got);
    check(got < 0 && err == ECHILD, what);
    sigprocmask(SIG_SETMASK, &old, NULL);
    set_chld(SIG_DFL, 0);
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);

    stop_continue_exit(0, "plain");
    stop_continue_exit(SA_NOCLDSTOP, "SA_NOCLDSTOP");
    waitid_continued();
    no_zombies(SIG_IGN, 0, "SIG_IGN");
    no_zombies(count, SA_NOCLDWAIT, "SA_NOCLDWAIT");

    // Back to the default: a child is a zombie until waited for.
    pid_t pid = fork();
    if (pid == 0)
        _exit(5);
    sleep_ms(200);
    int status = 0;
    check(waitpid(pid, &status, WNOHANG) == pid && WEXITSTATUS(status) == 5,
          "default action: the child waits as a zombie");

    printf("sigchld-flags: %d failure(s)\n", failures);
    return failures != 0;
}
