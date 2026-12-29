// fcntl F_SETOWN and F_GETOWN, as on Linux: the owner of an open file
// description is a process (a positive ID) or a process group (negative),
// shared by dup and fork, 0 for none; an ID nobody uses fails with ESRCH and
// INT_MIN with EINVAL; an O_PATH descriptor fails with EBADF. nginx sets its own process as the owner of each
// socketpair it opens to a worker (after FIONBIO and FIOASYNC) and gave up
// on the worker when this failed with EINVAL.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void expect(const char *what, long got, long want) {
    if (got != want) {
        printf("FAIL %s: %ld (%s), want %ld\n", what, got, got < 0 ? strerror(errno) : "-", want);
        failures++;
    }
}

static void expect_err(const char *what, int r, int want_errno) {
    if (r != -1 || errno != want_errno) {
        printf("FAIL %s: %d (%s), want %s\n", what, r, r < 0 ? strerror(errno) : "-", strerror(want_errno));
        failures++;
    }
}

static void owners(const char *kind, int fd) {
    char what[96];
    pid_t me = getpid(), group = getpgrp();
    snprintf(what, sizeof what, "%s: no owner at first", kind);
    expect(what, fcntl(fd, F_GETOWN), 0);
    snprintf(what, sizeof what, "%s: F_SETOWN to itself", kind);
    expect(what, fcntl(fd, F_SETOWN, me), 0);
    snprintf(what, sizeof what, "%s: F_GETOWN after it", kind);
    expect(what, fcntl(fd, F_GETOWN), me);
    snprintf(what, sizeof what, "%s: F_SETOWN to its process group", kind);
    expect(what, fcntl(fd, F_SETOWN, -group), 0);
    snprintf(what, sizeof what, "%s: F_GETOWN of a group", kind);
    expect(what, fcntl(fd, F_GETOWN), -group);
    snprintf(what, sizeof what, "%s: F_SETOWN to none", kind);
    expect(what, fcntl(fd, F_SETOWN, 0), 0);
    snprintf(what, sizeof what, "%s: F_GETOWN of none", kind);
    expect(what, fcntl(fd, F_GETOWN), 0);
}

int main(void) {
    // nginx's order on the channel to a worker.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 2;
    }
    int on = 1;
    expect("socketpair FIONBIO", ioctl(sv[0], FIONBIO, &on), 0);
    expect("socketpair FIOASYNC", ioctl(sv[0], FIOASYNC, &on), 0);
    expect("socketpair F_SETOWN", fcntl(sv[0], F_SETOWN, getpid()), 0);
    expect("socketpair F_GETOWN", fcntl(sv[0], F_GETOWN), getpid());
    expect("the other end has no owner", fcntl(sv[1], F_GETOWN), 0);

    // Shared by dup and by fork.
    int copy = dup(sv[0]);
    expect("dup shares the owner", fcntl(copy, F_GETOWN), getpid());
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0)
        _exit(fcntl(sv[0], F_GETOWN) == parent ? 0 : 1);
    int st = 0;
    waitpid(child, &st, 0);
    expect("fork shares the owner", WIFEXITED(st) ? WEXITSTATUS(st) : 99, 0);
    close(copy);
    owners("socketpair peer", sv[1]);
    close(sv[0]);
    close(sv[1]);

    int p[2];
    if (pipe(p) == 0) {
        owners("pipe", p[0]);
        close(p[0]);
        close(p[1]);
    }
    char file[64];
    snprintf(file, sizeof file, "/tmp/regress-fcntl-owner-%d", (int) getpid());
    int reg = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (reg >= 0) {
        owners("regular file", reg);
        close(reg);
        int path = open(file, O_PATH);
        if (path >= 0) {
            expect_err("F_GETOWN on O_PATH", fcntl(path, F_GETOWN), EBADF);
            expect_err("F_SETOWN on O_PATH", fcntl(path, F_SETOWN, getpid()), EBADF);
            close(path);
        } else {
            printf("FAIL open O_PATH: %s\n", strerror(errno));
            failures++;
        }
        unlink(file);
    }

    // A process that has been reaped: its ID is free.
    pid_t gone = fork();
    if (gone == 0)
        _exit(0);
    waitpid(gone, NULL, 0);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    expect_err("F_SETOWN to a reaped process", fcntl(s, F_SETOWN, gone), ESRCH);
    expect_err("F_SETOWN to a group nobody leads", fcntl(s, F_SETOWN, -gone), ESRCH);
    expect_err("F_SETOWN INT_MIN", fcntl(s, F_SETOWN, INT_MIN), EINVAL);
    expect("F_GETOWN after failed F_SETOWN", fcntl(s, F_GETOWN), 0);
    close(s);

    printf("fcntl-owner: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
