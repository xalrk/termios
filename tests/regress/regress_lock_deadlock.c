// F_SETLKW fails with EDEADLK when it would wait for a process that is
// itself waiting, directly or through others, for a lock of the caller, as
// Linux does; the emulator waited forever. A wait that does not close such
// a circle still waits and succeeds.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOLD_MS 300

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static char path[64];

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static int lk(int fd, int cmd, short type, off_t start) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = 1;
    return fcntl(fd, cmd, &fl);
}

static int open_file(void) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        exit(1);
    }
    return fd;
}

static void on_alarm(int sig) {
    (void) sig;
    static const char msg[] = "  FAIL  a lock wait never ended\nlock-deadlock: hung\n";
    write(1, msg, sizeof(msg) - 1);
    _exit(1);
}

// A child that locks byte own, says so, waits for byte want (if >= 0) and
// then holds both until told to finish (the pipe closes).
struct child {
    pid_t pid;
    int done;
};

static struct child start_child(int own, int want) {
    int ready[2], done[2];
    if (pipe(ready) != 0 || pipe(done) != 0)
        exit(1);
    pid_t pid = fork();
    if (pid == 0) {
        // Only its own pipe ends: another child's must reach end of file.
        for (int i = 3; i < 64; i++)
            if (i != ready[1] && i != done[0])
                close(i);
        alarm(10);
        int fd = open_file();
        int bad = lk(fd, F_SETLK, F_WRLCK, own) != 0;
        if (write(ready[1], "r", 1) != 1)
            _exit(1);
        if (want >= 0) {
            int r = lk(fd, F_SETLKW, F_WRLCK, want);
            if (r != 0) {
                printf("  FAIL  child waiting for byte %d: %s\n", want, strerror(errno));
                bad = 1;
            }
        }
        char c;
        while (read(done[0], &c, 1) > 0)
            ;
        _exit(bad);
    }
    close(ready[1]);
    close(done[0]);
    char c;
    if (read(ready[0], &c, 1) != 1)
        check(0, "child gets ready");
    close(ready[0]);
    if (want >= 0)
        sleep_ms(200); // the child is in its wait by now
    return (struct child) {pid, done[1]};
}

static void finish(struct child c) {
    close(c.done);
    int status;
    if (waitpid(c.pid, &status, 0) != c.pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        check(0, "child exits normally");
    }
}

int main(void) {
    signal(SIGALRM, on_alarm);
    snprintf(path, sizeof(path), "/tmp/regress_lock_deadlock.%d", (int) getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        return 1;
    }
    char what[160];

    // Two processes: the child holds byte 1 and waits for byte 0.
    check(lk(fd, F_SETLK, F_WRLCK, 0) == 0, "parent locks byte 0");
    struct child a = start_child(1, 0);
    alarm(5);
    errno = 0;
    int r = lk(fd, F_SETLKW, F_WRLCK, 1);
    int err = errno;
    alarm(0);
    snprintf(what, sizeof(what), "two processes: F_SETLKW on the waiting child's byte fails with EDEADLK (got %d, %s)",
        r, strerror(err));
    check(r == -1 && err == EDEADLK, what);
    check(lk(fd, F_SETLK, F_UNLCK, 0) == 0, "parent unlocks byte 0; the child gets it");
    finish(a);

    // Three processes in a circle: parent 0, b 1 (waits for 0), c 2 (waits for 1).
    check(lk(fd, F_SETLK, F_WRLCK, 0) == 0, "parent locks byte 0 again");
    struct child b = start_child(1, 0);
    struct child c = start_child(2, 1);
    alarm(5);
    errno = 0;
    r = lk(fd, F_SETLKW, F_WRLCK, 2);
    err = errno;
    alarm(0);
    snprintf(what, sizeof(what), "three processes: F_SETLKW closing the circle fails with EDEADLK (got %d, %s)",
        r, strerror(err));
    check(r == -1 && err == EDEADLK, what);
    check(lk(fd, F_SETLK, F_UNLCK, 0) == 0, "parent unlocks byte 0");
    finish(b);
    finish(c);

    // No circle: a child waits for the parent, the parent waits for another
    // child that does not wait; the parent's wait ends when that one exits.
    check(lk(fd, F_SETLK, F_WRLCK, 0) == 0, "parent locks byte 0 once more");
    struct child d = start_child(1, 0);
    struct child e = start_child(3, -1);
    // e is killed HOLD_MS from now, which lets go of byte 3.
    pid_t releaser = fork();
    if (releaser == 0) {
        sleep_ms(HOLD_MS);
        kill(e.pid, SIGKILL);
        _exit(0);
    }
    alarm(5);
    errno = 0;
    r = lk(fd, F_SETLKW, F_WRLCK, 3);
    err = errno;
    alarm(0);
    snprintf(what, sizeof(what), "no circle: F_SETLKW waits and succeeds (got %d, %s)", r, r == 0 ? "ok" : strerror(err));
    check(r == 0, what);
    waitpid(releaser, NULL, 0);
    close(e.done);
    waitpid(e.pid, NULL, 0);
    check(lk(fd, F_SETLK, F_UNLCK, 0) == 0, "parent unlocks byte 0");
    finish(d);

    close(fd);
    unlink(path);
    printf("lock-deadlock: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
