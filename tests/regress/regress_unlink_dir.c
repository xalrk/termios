// unlink() on a directory fails with EISDIR, as on Linux. A macOS host says
// EPERM, and musl's remove() falls back to rmdir() only on EISDIR, so
// remove() (and Java's File.delete()) never deleted a directory. On a Linux
// host this pins the result; the EPERM translation matters on Apple hosts.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    const char *dir = "/tmp/regress_unlink_dir";
    rmdir(dir);
    check(mkdir(dir, 0755) == 0, "mkdir");
    errno = 0;
    check(unlink(dir) == -1 && errno == EISDIR, "unlink(directory): EISDIR");
    check(remove(dir) == 0, "remove(empty directory) succeeds");
    struct stat st;
    check(stat(dir, &st) == -1 && errno == ENOENT, "the directory is gone");
    printf("unlink-dir: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
