// SIGTTOU and an orphaned process group, as Linux's tty_check_change has
// them. A process of a background group of the terminal's session:
//   writes with TOSTOP set, changes the settings (tcsetattr), flushes
//   (tcflush) or sets the foreground group (tcsetpgrp): its group stops
//   with SIGTTOU; with SIGTTOU ignored or blocked, the call goes on. A write
//   without TOSTOP goes on. iSH never sent SIGTTOU: a background `stty`,
//   `less` or `vim` changed the terminal under the shell.
//   in an orphaned group (no member has a parent in another group of the
//   session), the calls that would stop it fail with EIO instead: nobody is
//   left to continue it. iSH stopped a background reader for ever.
// A session leader with a pty as its terminal runs the background jobs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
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

// What became of pid within ms: the stop signal (WIFSTOPPED), else 1000 +
// the exit status, else 0 for still running.
static int outcome(pid_t pid, long ms) {
    for (long waited = 0; waited < ms; waited += 5) {
        int status;
        pid_t r = waitpid(pid, &status, WUNTRACED | WNOHANG);
        if (r == pid) {
            if (WIFSTOPPED(status))
                return WSTOPSIG(status);
            if (WIFEXITED(status))
                return 1000 + WEXITSTATUS(status);
            return -1;
        }
        if (r < 0)
            return -1;
        sleep_ms(5);
    }
    return 0;
}

static int slave = -1;

enum op { OP_WRITE, OP_TCSETATTR, OP_TCFLUSH, OP_TCSETPGRP };
static const char *op_names[] = {"write", "tcsetattr", "tcflush", "tcsetpgrp"};

// The call, from the caller's background group: 0 when it went on.
static int do_op(enum op op) {
    struct termios t;
    switch (op) {
        case OP_WRITE:
            return write(slave, "", 1) == 1 ? 0 : errno;
        case OP_TCSETATTR:
            if (tcgetattr(slave, &t) != 0)
                return errno;
            return tcsetattr(slave, TCSANOW, &t) == 0 ? 0 : errno;
        case OP_TCFLUSH:
            return tcflush(slave, TCIFLUSH) == 0 ? 0 : errno;
        case OP_TCSETPGRP:
            return tcsetpgrp(slave, getpgrp()) == 0 ? 0 : errno;
    }
    return -1;
}

static void set_tostop(int on) {
    struct termios t;
    tcgetattr(slave, &t);
    if (on)
        t.c_lflag |= TOSTOP;
    else
        t.c_lflag &= ~TOSTOP;
    tcsetattr(slave, TCSANOW, &t);
}

// mode 0: SIGTTOU default; 1: ignored; 2: blocked.
static void background(enum op op, int mode, int expect_stop) {
    pid_t child = fork();
    if (child == 0) {
        setpgid(0, 0);
        if (mode == 0)
            signal(SIGTTOU, SIG_DFL);
        else if (mode == 1)
            signal(SIGTTOU, SIG_IGN);
        else {
            signal(SIGTTOU, SIG_DFL);
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGTTOU);
            sigprocmask(SIG_BLOCK, &set, NULL);
        }
        sleep_ms(50);
        _exit(do_op(op));
    }
    setpgid(child, child);
    int got = outcome(child, 3000);
    static const char *modes[] = {"default", "ignored", "blocked"};
    char what[160];
    if (expect_stop)
        snprintf(what, sizeof(what), "%s from the background, SIGTTOU %s: stopped by SIGTTOU (%d)",
                 op_names[op], modes[mode], got);
    else
        snprintf(what, sizeof(what), "%s from the background, SIGTTOU %s: goes on (%d)",
                 op_names[op], modes[mode], got);
    check(expect_stop ? got == SIGTTOU : got == 1000, what);
    if (got != 1000) {
        kill(-child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    // The foreground back to this group (a tcsetpgrp that went on took it).
    tcsetpgrp(slave, getpgrp());
}

// In an orphaned group: the parent of the only member left has exited and
// been waited for. (The member waited only for its parent to change: on
// Linux it is reparented before its old parent is a zombie, and until then
// that parent still kept the group from being orphaned.)
static void orphaned(enum op op, int tostop, int expect) {
    int p[2], go[2];
    if (pipe(p) < 0 || pipe(go) < 0)
        exit(2);
    pid_t middle = fork();
    if (middle == 0) {
        setpgid(0, 0);
        pid_t member = fork();
        if (member == 0) {
            signal(SIGTTOU, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            close(p[0]);
            close(go[1]);
            // Once the middle process has gone and been waited for.
            char c;
            if (read(go[0], &c, 1) != 1)
                _exit(4);
            int r;
            if (op == OP_WRITE && tostop < 0) {
                char c;
                r = read(slave, &c, 1) == 1 ? 0 : errno;
            } else {
                r = do_op(op);
            }
            if (write(p[1], &r, sizeof(r)) != sizeof(r))
                _exit(3);
            _exit(0);
        }
        _exit(0);
    }
    close(p[1]);
    close(go[0]);
    setpgid(middle, middle);
    if (tostop > 0)
        set_tostop(1);
    waitpid(middle, NULL, 0);
    if (write(go[1], "g", 1) != 1)
        exit(2);
    close(go[1]);
    int r = -1;
    // A member that stopped writes nothing: the read waits for the alarm
    // below, and a group that stops is killed.
    alarm(5);
    ssize_t n = read(p[0], &r, sizeof(r));
    alarm(60);
    close(p[0]);
    if (n != sizeof(r))
        kill(-middle, SIGKILL);
    char what[160];
    snprintf(what, sizeof(what), "%s in an orphaned background group: %s (%s)",
             tostop < 0 ? "read" : op_names[op], expect == EIO ? "EIO" : "goes on",
             n != sizeof(r) ? "stopped" : r == 0 ? "went on" : strerror(r));
    check(n == sizeof(r) && r == expect, what);
    if (tostop > 0)
        set_tostop(0);
}

static void on_alarm(int sig) {
    (void) sig;
}

static int session(void) {
    if (setsid() < 0)
        return 200;
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0)
        return 201;
    char *name = ptsname(master);
    slave = name ? open(name, O_RDWR) : -1;
    if (slave < 0 || ioctl(slave, TIOCSCTTY, 0) != 0)
        return 202;
    if (tcsetpgrp(slave, getpgrp()) != 0)
        return 203;
    // This shell-like leader changes the terminal from any group.
    signal(SIGTTOU, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);

    background(OP_WRITE, 0, 0);
    set_tostop(1);
    background(OP_WRITE, 0, 1);
    background(OP_WRITE, 1, 0);
    background(OP_WRITE, 2, 0);
    set_tostop(0);
    background(OP_TCSETATTR, 0, 1);
    background(OP_TCSETATTR, 1, 0);
    background(OP_TCSETATTR, 2, 0);
    background(OP_TCFLUSH, 0, 1);
    background(OP_TCSETPGRP, 0, 1);
    background(OP_TCSETPGRP, 2, 0);

    orphaned(OP_WRITE, -1, EIO);
    orphaned(OP_WRITE, 1, EIO);
    orphaned(OP_TCSETATTR, 0, EIO);
    orphaned(OP_WRITE, 0, 0);
    return failures;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t leader = fork();
    if (leader == 0)
        _exit(session());
    int status = 0;
    waitpid(leader, &status, 0);
    failures = WIFEXITED(status) ? WEXITSTATUS(status) : 100;
    if (failures >= 200)
        printf("  FAIL  set up (step %d, or the session leader was killed)\n", failures - 200);
    printf("ttou-group: %d failure(s)\n", failures);
    return failures != 0;
}
