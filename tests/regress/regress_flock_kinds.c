// flock() on pipes, sockets, /proc files and device nodes, which Linux
// allows on any open file. iSH answered EBADF for every file system without
// a flock of its own. Locks belong to the open file description: the two
// ends of a pipe are one file, dup shares a lock, a conflicting request waits
// (or fails with EWOULDBLOCK), a signal ends the wait with EINTR, and the
// last close of the description releases it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void checkf(int ok, const char *fmt, const char *name) {
    char what[160];
    snprintf(what, sizeof(what), fmt, name);
    check(ok, what);
}

static int would_block(int fd, int op) {
    errno = 0;
    return flock(fd, op | LOCK_NB) == -1 && errno == EWOULDBLOCK;
}

static void on_alarm(int sig) {
    (void) sig;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

// a and b are two open file descriptions of one file.
static void two_descriptions(const char *name, int a, int b) {
    checkf(flock(a, LOCK_EX) == 0, "%s: LOCK_EX", name);
    checkf(would_block(b, LOCK_EX), "%s: the other description's LOCK_EX would block", name);
    checkf(would_block(b, LOCK_SH), "%s: and its LOCK_SH too", name);
    int d = dup(a);
    checkf(flock(d, LOCK_EX | LOCK_NB) == 0, "%s: a dup shares the lock", name);

    // A waiter is granted the lock when it goes, and a signal ends a wait.
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction sa = {.sa_handler = on_alarm}; // no SA_RESTART
        sigaction(SIGALRM, &sa, NULL);
        alarm(1);
        errno = 0;
        int interrupted = flock(b, LOCK_EX) == -1 && errno == EINTR;
        alarm(0);
        if (!interrupted)
            _exit(1);
        // Now wait for the parent to let go.
        _exit(flock(b, LOCK_EX) == 0 ? 0 : 2);
    }
    sleep_ms(1500);
    checkf(flock(a, LOCK_SH) == 0, "%s: convert to LOCK_SH", name);
    sleep_ms(200);
    int status = -1;
    checkf(waitpid(pid, &status, WNOHANG) == 0, "%s: the waiter still waits for LOCK_EX", name);
    checkf(flock(d, LOCK_UN) == 0, "%s: LOCK_UN through the dup", name);
    waitpid(pid, &status, 0);
    checkf(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "%s: a signal ended the first wait (EINTR), the second got the lock", name);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        printf("        child status %#x\n", status);
    // The child's lock belongs to the description, which b still holds here.
    checkf(would_block(a, LOCK_SH), "%s: the child's lock stays with the description after its exit", name);
    checkf(flock(b, LOCK_UN) == 0, "%s: LOCK_UN of it here", name);
    checkf(flock(a, LOCK_EX | LOCK_NB) == 0, "%s: LOCK_EX again", name);

    // Released on the last close of the description only.
    close(d);
    d = dup(a);
    close(a);
    checkf(would_block(b, LOCK_SH), "%s: still held after closing one of two descriptors", name);
    close(d);
    checkf(flock(b, LOCK_SH | LOCK_NB) == 0, "%s: released by the last close", name);
    checkf(flock(b, LOCK_UN) == 0, "%s: LOCK_UN", name);
    close(b);
}

static void by_path(const char *name, const char *path, int flags) {
    int a = open(path, flags), b = open(path, flags);
    if (a < 0 || b < 0) {
        printf("  note  %s: cannot open %s (%s): not tried\n", name, path, strerror(errno));
        if (a >= 0)
            close(a);
        if (b >= 0)
            close(b);
        return;
    }
    two_descriptions(name, a, b);
}

int main(void) {
    int p[2];
    check(pipe(p) == 0, "make a pipe");
    two_descriptions("pipe", p[0], p[1]);

    int s[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0, "make a socket pair");
    check(flock(s[0], LOCK_EX | LOCK_NB) == 0, "socket: LOCK_EX");
    check(flock(s[1], LOCK_EX | LOCK_NB) == 0, "socket: the other socket is another file");
    check(flock(s[0], LOCK_SH | LOCK_NB) == 0 && flock(s[0], LOCK_UN) == 0, "socket: convert and unlock");
    pid_t pid = fork();
    if (pid == 0)
        _exit(flock(s[1], LOCK_EX | LOCK_NB) == 0 ? 0 : 1); // the parent's description
    int status = -1;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "socket: a forked child shares the lock");
    close(s[0]);
    close(s[1]);

    by_path("/proc file", "/proc/version", O_RDONLY);
    by_path("device node", "/dev/null", O_RDWR);

    errno = 0;
    check(flock(p[1] + 100, LOCK_EX) == -1 && errno == EBADF, "a closed descriptor: EBADF");
    int dir = open("/", O_PATH);
    errno = 0;
    check(dir >= 0 && flock(dir, LOCK_EX) == -1 && errno == EBADF, "an O_PATH descriptor: EBADF");
    close(dir);
    int q[2];
    check(pipe(q) == 0, "make another pipe");
    errno = 0;
    check(flock(q[0], 0) == -1 && errno == EINVAL, "no operation: EINVAL");
    errno = 0;
    check(flock(q[0], LOCK_SH | LOCK_EX) == -1 && errno == EINVAL, "two operations: EINVAL");

    printf("flock-kinds: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
