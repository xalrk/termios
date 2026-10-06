// fcntl record locks on descriptors iSH makes without a filesystem inode
// (pipes, sockets, the session terminal). iSH dereferenced the NULL inode
// and crashed; Linux grants the lock and F_GETLK finds none held.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int setlk(int fd, int cmd, short type) {
    struct flock fl = { .l_type = type, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    return fcntl(fd, cmd, &fl);
}

static int getlk_unlocked(int fd, short type) {
    struct flock fl = { .l_type = type, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    return fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type == F_UNLCK;
}

static void exercise(const char *name, int rfd, int wfd) {
    char what[128];
    snprintf(what, sizeof what, "%s: F_SETLK read lock", name);
    check(setlk(rfd, F_SETLK, F_RDLCK) == 0, what);
    snprintf(what, sizeof what, "%s: F_SETLKW write lock", name);
    check(setlk(wfd, F_SETLKW, F_WRLCK) == 0, what);
    snprintf(what, sizeof what, "%s: F_GETLK finds none held", name);
    check(getlk_unlocked(rfd, F_RDLCK), what);
    snprintf(what, sizeof what, "%s: F_SETLK unlock", name);
    check(setlk(wfd, F_SETLK, F_UNLCK) == 0, what);
    snprintf(what, sizeof what, "%s: F_SETLK write lock again", name);
    check(setlk(wfd, F_SETLK, F_WRLCK) == 0, what);
    snprintf(what, sizeof what, "%s: close with a lock held", name);
    check(close(rfd) == 0 && close(wfd) == 0, what);
}

int main(void) {
    int p[2];
    check(pipe(p) == 0, "pipe");
    exercise("pipe", p[0], p[1]);
    int s[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0, "socketpair");
    exercise("socketpair", s[0], s[1]);
    printf("fcntl-lock-noinode: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
