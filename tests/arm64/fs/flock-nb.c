// flock(2) error values: a contended non-blocking lock must fail with
// EWOULDBLOCK (EAGAIN), an invalid operation with EINVAL. The emulator once
// returned the host's raw -1, which the guest reads as EPERM.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

static int failures;

static void expect(const char *what, int r, int want_errno) {
    int got = r < 0 ? errno : 0;
    if ((want_errno == 0 && r != 0) || (want_errno != 0 && (r != -1 || got != want_errno))) {
        printf("FAIL %s: returned %d errno %d (%s), expected errno %d\n", what, r, got, strerror(got), want_errno);
        failures++;
    } else {
        printf("%s: %s\n", what, want_errno ? strerror(want_errno) : "ok");
    }
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/tmp/flock-nb.lock";
    int a = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    int b = open(path, O_RDWR); // a second open file description
    if (a < 0 || b < 0) { perror("open"); return 2; }
    expect("LOCK_EX on a", flock(a, LOCK_EX), 0);
    expect("LOCK_EX|LOCK_NB on b while a holds LOCK_EX", flock(b, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    expect("LOCK_SH|LOCK_NB on b while a holds LOCK_EX", flock(b, LOCK_SH | LOCK_NB), EWOULDBLOCK);
    expect("LOCK_UN on a", flock(a, LOCK_UN), 0);
    expect("LOCK_SH on a", flock(a, LOCK_SH), 0);
    expect("LOCK_SH|LOCK_NB on b while a holds LOCK_SH", flock(b, LOCK_SH | LOCK_NB), 0);
    expect("LOCK_EX|LOCK_NB on a while b holds LOCK_SH", flock(a, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    expect("flock with no operation", flock(a, 0), EINVAL);
    expect("flock on a closed fd", flock(1000, LOCK_SH), EBADF);
    close(a);
    close(b);
    unlink(path);
    if (failures) { printf("flock-nb-failed failures=%d\n", failures); return 1; }
    printf("flock-nb-ok\n");
    return 0;
}
