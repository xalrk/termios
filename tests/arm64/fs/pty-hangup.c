// How each side of a pseudo-terminal learns that the other side is gone, as
// screen, mosh, tmux and programs that run commands in a pty rely on:
// - the slave closed: the master reads what is left, then EIO; poll says
//   POLLHUP; the slave can be opened again;
// - the master closed: the slave's session leader gets SIGHUP; the slave
//   reads end of file, writes fail with EIO, poll says POLLHUP;
// - the session leader exits: its terminal's foreground group gets SIGHUP;
// - opening /dev/ptmx never makes the master a controlling terminal.
// The program checks its own results, so it runs natively and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL line %d: ", __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static int open_master(char *name, size_t size) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0 || ptsname_r(m, name, size) != 0) {
        perror("pty");
        exit(2);
    }
    return m;
}

static short poll_one(int fd, short events, int ms) {
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, ms) > 0 ? p.revents : 0;
}

// Linux hands a line and its end over in one or two parts.
static ssize_t read_all(int fd, char *buf, size_t size) {
    size_t got = 0;
    ssize_t r = 0;
    while (got < size && (poll_one(fd, POLLIN, 2000) & POLLIN) && (r = read(fd, buf + got, size - got)) > 0)
        got += r;
    return got > 0 ? (ssize_t) got : r;
}

static const char *err_or(ssize_t r, const char *ok) {
    if (r >= 0)
        return ok;
    return errno == EIO ? "EIO" : errno == EAGAIN ? "EAGAIN" : errno == ENXIO ? "ENXIO" : strerror(errno);
}

// The slave's last close, after output the master has not read yet.
static void slave_closes(void) {
    char name[64];
    int m = open_master(name, sizeof name);
    pid_t child = fork();
    if (child == 0) {
        setsid();
        int s = open(name, O_RDWR);
        _exit(s >= 0 && write(s, "bye\n", 4) == 4 ? 0 : 1);
    }
    int status;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child could not write to the slave");
    short ev = poll_one(m, POLLIN, 2000);
    CHECK(ev & POLLIN, "poll with output left: %#x, no POLLIN", ev);
    char buf[64];
    ssize_t r = read_all(m, buf, 5);
    CHECK(r == 5 && memcmp(buf, "bye\r\n", 5) == 0, "output left after the slave closed: %zd bytes", r);
    printf("slave closed, output: %zd bytes\n", r);
    r = read(m, buf, sizeof buf);
    printf("slave closed, then: %s\n", err_or(r, "data"));
    CHECK(r < 0 && errno == EIO, "read once the output is read: %s, Linux gives EIO", err_or(r, "data"));
    ev = poll_one(m, POLLIN, 2000);
    CHECK((ev & POLLHUP) && !(ev & POLLIN), "poll after the slave closed: %#x, Linux gives POLLHUP", ev);

    // The slave can be opened again, and the master works with it.
    int s = open(name, O_RDWR | O_NOCTTY);
    CHECK(s >= 0, "open the slave again: %s", strerror(errno));
    if (s >= 0) {
        struct termios t;
        CHECK(tcgetattr(s, &t) == 0, "tcgetattr");
        t.c_lflag &= ~ECHO;
        CHECK(tcsetattr(s, TCSANOW, &t) == 0, "tcsetattr");
        CHECK(write(m, "x\n", 2) == 2, "write to the master after the slave was opened again: %s", err_or(-1, ""));
        CHECK(poll_one(s, POLLIN, 2000) & POLLIN, "input does not reach the slave opened again");
        r = read(s, buf, sizeof buf);
        CHECK(r == 2 && memcmp(buf, "x\n", 2) == 0, "slave opened again reads %zd bytes", r);
        CHECK(write(s, "y\n", 2) == 2, "write to the slave opened again");
        CHECK(poll_one(m, POLLIN, 2000) & POLLIN, "output of the slave opened again does not reach the master");
        r = read_all(m, buf, 3);
        CHECK(r == 3 && memcmp(buf, "y\r\n", 3) == 0, "master reads %zd bytes from the slave opened again", r);
        close(s);
    }
    close(m);
}

static volatile sig_atomic_t got_hup;
static void on_hup(int sig) {
    (void) sig;
    got_hup = 1;
}

// The master's last close, with the slave the controlling terminal of a
// session leader waiting for SIGHUP.
static void master_closes(void) {
    char name[64];
    int m = open_master(name, sizeof name);
    int ready[2];
    if (pipe(ready) < 0)
        exit(2);
    pid_t child = fork();
    if (child == 0) {
        close(m);
        setsid();
        int s = open(name, O_RDWR);
        struct sigaction sa = {.sa_handler = on_hup};
        sigaction(SIGHUP, &sa, NULL);
        sigset_t block, old;
        sigemptyset(&block);
        sigaddset(&block, SIGHUP);
        sigprocmask(SIG_BLOCK, &block, &old);
        if (write(ready[1], "r", 1) != 1)
            _exit(2);
        alarm(10);
        while (!got_hup)
            sigsuspend(&old);
        alarm(0);
        char c;
        ssize_t r = read(s, &c, 1);
        const char *rd = r == 0 ? "eof" : err_or(r, "data");
        ssize_t w = write(s, "z", 1);
        const char *wr = err_or(w, "ok");
        short ev = poll_one(s, POLLIN, 2000);
        printf("master closed: SIGHUP, read %s, write %s, poll%s\n", rd, wr, ev & POLLHUP ? " POLLHUP" : "");
        bool ok = r == 0 && w < 0 && errno == EIO && (ev & POLLHUP);
        _exit(ok ? 0 : 1);
    }
    char c;
    CHECK(read(ready[0], &c, 1) == 1, "child not ready");
    close(m);
    int status;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "slave side after the master closed (%s)", WIFSIGNALED(status) ? "killed: no SIGHUP" : "see above");
    close(ready[0]);
    close(ready[1]);
}

static int hup_result = -1;

static void *wait_for_hup(void *arg) {
    (void) arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGHUP);
    alarm(10);
    int sig = sigwaitinfo(&set, NULL);
    _exit(sig == SIGHUP && write(hup_result, "H", 1) == 1 ? 0 : 1);
}

// The master's last close when the session leader's first thread has ended
// and another thread carries on: the process still gets SIGHUP.
static void master_closes_leader_thread_gone(void) {
    char name[64];
    int m = open_master(name, sizeof name);
    int result[2], ready[2];
    if (pipe(result) < 0 || pipe(ready) < 0)
        exit(2);
    pid_t child = fork();
    if (child == 0) {
        close(m);
        setsid();
        if (open(name, O_RDWR) < 0)
            _exit(2);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGHUP);
        sigprocmask(SIG_BLOCK, &set, NULL);
        hup_result = result[1];
        pthread_t thread;
        if (pthread_create(&thread, NULL, wait_for_hup, NULL) != 0 || write(ready[1], "r", 1) != 1)
            _exit(2);
        pthread_exit(NULL);
    }
    close(result[1]);
    char c = 0;
    CHECK(read(ready[0], &c, 1) == 1, "child not ready");
    // Give the first thread time to end; the check holds either way.
    struct timespec pause = {0, 200 * 1000000L};
    nanosleep(&pause, NULL);
    close(m);
    short ev = poll_one(result[0], POLLIN, 5000);
    ssize_t r = (ev & POLLIN) ? read(result[0], &c, 1) : -1;
    printf("master closed, leader thread gone: %s\n", r == 1 && c == 'H' ? "SIGHUP" : "no SIGHUP");
    CHECK(r == 1 && c == 'H', "no SIGHUP for a session leader whose first thread has ended");
    int status;
    waitpid(child, &status, 0);
    close(result[0]);
    close(ready[0]);
    close(ready[1]);
}

// The session leader exits while another process group is in the foreground.
static void leader_exits(void) {
    char name[64];
    int m = open_master(name, sizeof name);
    int result[2], ready[2];
    if (pipe(result) < 0 || pipe(ready) < 0)
        exit(2);
    pid_t leader = fork();
    if (leader == 0) {
        setsid();
        int s = open(name, O_RDWR);
        pid_t job = fork();
        if (job == 0) {
            setpgid(0, 0);
            signal(SIGTTOU, SIG_IGN);
            if (tcsetpgrp(s, getpid()) < 0)
                _exit(3);
            struct sigaction sa = {.sa_handler = on_hup};
            sigaction(SIGHUP, &sa, NULL);
            sigset_t block, old;
            sigemptyset(&block);
            sigaddset(&block, SIGHUP);
            sigprocmask(SIG_BLOCK, &block, &old);
            if (write(ready[1], "r", 1) != 1)
                _exit(2);
            alarm(10);
            while (!got_hup)
                sigsuspend(&old);
            _exit(write(result[1], "H", 1) == 1 ? 0 : 2);
        }
        char c;
        _exit(read(ready[0], &c, 1) == 1 ? 0 : 1);
    }
    close(result[1]);
    int status;
    waitpid(leader, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "leader did not see the job ready");
    char c = 0;
    short ev = poll_one(result[0], POLLIN, 5000);
    ssize_t r = (ev & POLLIN) ? read(result[0], &c, 1) : -1;
    printf("leader exited: foreground job %s\n", r == 1 && c == 'H' ? "got SIGHUP" : "got no SIGHUP");
    CHECK(r == 1 && c == 'H', "foreground job got no SIGHUP when the session leader exited");
    close(result[0]);
    close(m);
}

// A session leader without a terminal opens /dev/ptmx.
static void master_not_controlling(void) {
    pid_t child = fork();
    if (child == 0) {
        setsid();
        int m = open("/dev/ptmx", O_RDWR);
        int t = open("/dev/tty", O_RDWR);
        printf("ptmx opened by a session leader: /dev/tty %s\n", t >= 0 ? "opens" : err_or(-1, ""));
        _exit(m >= 0 && t < 0 && errno == ENXIO ? 0 : 1);
    }
    int status;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the master became a controlling terminal");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    slave_closes();
    master_closes();
    master_closes_leader_thread_gone();
    leader_exits();
    master_not_controlling();
    if (failures) {
        printf("pty-hangup: %d failure(s)\n", failures);
        return 1;
    }
    printf("pty-hangup-ok\n");
    return 0;
}
