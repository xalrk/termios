// Open file description locks (F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW):
// the lock belongs to the open file description, so it is shared by dup and
// fork, survives the close of other descriptors, goes with the last close of
// that description, and conflicts with every other owner, including the
// process's own POSIX locks and its other opens of the file. The emulator
// failed every OFD command with EINVAL.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef F_OFD_GETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static char path[64];

static int lk(int fd, int cmd, short type, off_t start, off_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    return fcntl(fd, cmd, &fl);
}

// errno of a lock request, 0 when it was granted.
static int try(int fd, int cmd, short type, off_t start, off_t len) {
    errno = 0;
    return lk(fd, cmd, type, start, len) == 0 ? 0 : errno;
}

static int busy(int err) { return err == EAGAIN || err == EACCES; }

static int open_file(void) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        exit(1);
    }
    return fd;
}

int main(void) {
    char what[200];
    snprintf(path, sizeof(path), "/tmp/regress_ofd_lock.%d", (int) getpid());
    int a = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (a < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        return 1;
    }
    int b = open_file();

    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_len = 1;
    fl.l_pid = getpid();
    errno = 0;
    int r = fcntl(a, F_OFD_SETLK, &fl);
    snprintf(what, sizeof(what), "F_OFD_SETLK with l_pid set fails with EINVAL (got %d, %s)", r, strerror(errno));
    check(r == -1 && errno == EINVAL, what);
    errno = 0;
    r = fcntl(a, F_OFD_GETLK, &fl);
    snprintf(what, sizeof(what), "F_OFD_GETLK with l_pid set fails with EINVAL (got %d, %s)", r, strerror(errno));
    check(r == -1 && errno == EINVAL, what);

    int err = try(a, F_OFD_SETLK, F_WRLCK, 0, 10);
    snprintf(what, sizeof(what), "F_OFD_SETLK write lock on bytes 0-9 (%s)", strerror(err));
    check(err == 0, what);
    err = try(b, F_OFD_SETLK, F_WRLCK, 5, 1);
    snprintf(what, sizeof(what), "another open of the file in the same process conflicts (%s)", strerror(err));
    check(busy(err), what);
    err = try(b, F_OFD_SETLK, F_RDLCK, 5, 1);
    check(busy(err), "a read lock conflicts with it too");
    err = try(b, F_SETLK, F_RDLCK, 5, 1);
    snprintf(what, sizeof(what), "the process's own POSIX lock conflicts with it (%s)", strerror(err));
    check(busy(err), what);
    check(try(b, F_OFD_SETLK, F_WRLCK, 10, 1) == 0 && try(b, F_OFD_SETLK, F_UNLCK, 10, 1) == 0,
        "a byte outside the range locks at once");

    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_start = 3;
    fl.l_len = 1;
    r = fcntl(b, F_OFD_GETLK, &fl);
    snprintf(what, sizeof(what), "F_OFD_GETLK reports the lock with l_pid -1 (got %d type %d start %lld len %lld pid %d)",
        r, fl.l_type, (long long) fl.l_start, (long long) fl.l_len, (int) fl.l_pid);
    check(r == 0 && fl.l_type == F_WRLCK && fl.l_start == 0 && fl.l_len == 10 && fl.l_pid == -1, what);
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_start = 3;
    fl.l_len = 1;
    r = fcntl(b, F_GETLK, &fl);
    snprintf(what, sizeof(what), "F_GETLK reports it with l_pid -1 as well (got %d type %d pid %d)",
        r, fl.l_type, (int) fl.l_pid);
    check(r == 0 && fl.l_type == F_WRLCK && fl.l_pid == -1, what);
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_len = 1;
    r = fcntl(a, F_OFD_GETLK, &fl);
    check(r == 0 && fl.l_type == F_UNLCK, "F_OFD_GETLK on the owner's description finds no conflict");

    // dup shares the description, and with it the lock.
    int d = dup(a);
    check(try(d, F_OFD_SETLK, F_WRLCK, 0, 20) == 0, "a dup of the owner extends the lock (same owner)");
    close(d);
    err = try(b, F_OFD_SETLK, F_WRLCK, 15, 1);
    snprintf(what, sizeof(what), "closing the dup keeps the lock (%s)", strerror(err));
    check(busy(err), what);

    // Closing another descriptor of the file drops POSIX locks, not OFD ones.
    int c = open_file();
    close(c);
    check(busy(try(b, F_OFD_SETLK, F_WRLCK, 15, 1)), "closing another open of the file keeps the lock");

    // Splitting: unlocking the middle of the range frees only that part.
    check(try(a, F_OFD_SETLK, F_UNLCK, 4, 2) == 0, "unlock bytes 4-5 through the owner");
    check(try(b, F_OFD_SETLK, F_WRLCK, 4, 2) == 0, "bytes 4-5 now lock through the other open");
    check(busy(try(b, F_OFD_SETLK, F_WRLCK, 3, 1)) && busy(try(b, F_OFD_SETLK, F_WRLCK, 6, 1)),
        "bytes 3 and 6 stay locked");
    check(try(b, F_OFD_SETLK, F_UNLCK, 0, 0) == 0, "the other open drops its locks");

    // fork shares the description: the child is the same owner for OFD
    // locks, and a different owner for its POSIX locks. Its exit leaves the
    // lock in place, since the parent still holds the description.
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        check(try(a, F_OFD_SETLK, F_WRLCK, 0, 30) == 0, "child: the inherited description extends the lock");
        err = try(a, F_SETLK, F_WRLCK, 25, 1);
        snprintf(what, sizeof(what), "child: its POSIX lock through the same descriptor conflicts (%s)", strerror(err));
        check(busy(err), what);
        _exit(failures);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        check(0, "child exits normally");
    } else {
        failures += WEXITSTATUS(status);
    }
    err = try(b, F_OFD_SETLK, F_WRLCK, 25, 1);
    snprintf(what, sizeof(what), "the child's exit keeps the lock it extended (%s)", strerror(err));
    check(busy(err), what);

    // Read locks of two descriptions share.
    check(try(a, F_OFD_SETLK, F_RDLCK, 0, 30) == 0, "the owner turns its lock into a read lock");
    check(try(b, F_OFD_SETLK, F_RDLCK, 0, 30) == 0, "a second description takes a read lock too");
    check(busy(try(b, F_OFD_SETLK, F_WRLCK, 0, 1)), "a write lock still conflicts with the first's read lock");
    check(try(b, F_OFD_SETLK, F_UNLCK, 0, 0) == 0, "the second description unlocks");

    // The last close of the description releases the lock.
    close(a);
    err = try(b, F_OFD_SETLK, F_WRLCK, 0, 30);
    snprintf(what, sizeof(what), "the last close of the description releases it (%s)", strerror(err));
    check(err == 0, what);
    close(b);

    unlink(path);
    printf("ofd-lock: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
