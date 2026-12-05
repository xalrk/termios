// Strings from the guest that do not end within the emulator's buffer: a
// path of PATH_MAX bytes or more fails (Linux: ENAMETOOLONG; the emulator
// may say EFAULT). The emulator used to leave such a buffer unterminated and
// read past it, so symlink() stored bytes of its own stack in the link.
// PR_SET_NAME keeps the first 15 bytes of a longer name, as on Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static int too_long(int r, int err) {
    return r == -1 && (err == ENAMETOOLONG || err == EFAULT);
}

int main(void) {
    char what[160], link[64];
    snprintf(link, sizeof(link), "/tmp/regress_long_strings.%d", (int) getpid());
    for (size_t n = 4096; n <= 8192; n += 4096) {
        char *s = malloc(n + 1);
        memset(s, 'a', n);
        s[n] = '\0';
        errno = 0;
        int r = symlink(s, link);
        int err = errno;
        snprintf(what, sizeof(what), "symlink with a %zu-byte target fails (got %d, %s)", n, r, strerror(err));
        check(too_long(r, err), what);
        if (r == 0)
            unlink(link);
        errno = 0;
        r = open(s, O_RDONLY);
        err = errno;
        snprintf(what, sizeof(what), "open of a %zu-byte path fails (got %d, %s)", n, r, strerror(err));
        check(too_long(r, err), what);
        if (r >= 0)
            close(r);
        free(s);
    }

    char name[32] = "";
    check(prctl(PR_SET_NAME, "abcdefghijklmnopqrstuvwxyz", 0, 0, 0) == 0, "PR_SET_NAME with a 26-byte name succeeds");
    prctl(PR_GET_NAME, name, 0, 0, 0);
    snprintf(what, sizeof(what), "PR_GET_NAME gives its first 15 bytes (got \"%s\")", name);
    check(strcmp(name, "abcdefghijklmno") == 0, what);
    check(prctl(PR_SET_NAME, "fifteen-bytes-x", 0, 0, 0) == 0, "PR_SET_NAME with a 15-byte name succeeds");
    prctl(PR_GET_NAME, name, 0, 0, 0);
    check(strcmp(name, "fifteen-bytes-x") == 0, "PR_GET_NAME gives it back");

    printf("long-strings: %d failure(s)\n", failures);
    return failures != 0;
}
