// An emptied pipe whose writers are gone polls POLLHUP alone on Linux.
// Darwin hosts report POLLIN|POLLHUP, and CoreCLR's shutdown thread, waiting
// for the bare POLLHUP, spun in ppoll. On a Linux host this pins the
// expected result; the Darwin translation runs only on Apple hosts.
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static short poll_now(int fd) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, 0) < 0)
        return -1;
    return p.revents;
}

int main(void) {
    int p[2];
    check(pipe(p) == 0, "pipe");
    check(poll_now(p[0]) == 0, "empty pipe with a writer: nothing ready");
    check(write(p[1], "abc", 3) == 3, "write 3 bytes");
    close(p[1]);
    short r = poll_now(p[0]);
    check((r & POLLIN) && (r & POLLHUP), "data left, writer gone: POLLIN|POLLHUP");
    char buf[8];
    check(read(p[0], buf, sizeof buf) == 3, "read the 3 bytes");
    r = poll_now(p[0]);
    check(r == POLLHUP, "emptied, writer gone: POLLHUP only");
    check(read(p[0], buf, sizeof buf) == 0, "read returns 0 (EOF)");
    close(p[0]);
    printf("pipe-pollhup: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
