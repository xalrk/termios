// statx(AT_FDCWD, "", AT_EMPTY_PATH) describes the working directory, as on
// Linux. The emulator took AT_FDCWD for a descriptor there and crashed.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    struct stat cwd;
    check(chdir("/tmp") == 0 && stat(".", &cwd) == 0, "chdir /tmp");
    struct statx sx;
    memset(&sx, 0, sizeof(sx));
    int r = statx(AT_FDCWD, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx);
    check(r == 0, "statx(AT_FDCWD, \"\", AT_EMPTY_PATH) succeeds");
    check(r == 0 && S_ISDIR(sx.stx_mode) && sx.stx_ino == cwd.st_ino, "it describes the working directory");
    printf("statx-cwd: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
