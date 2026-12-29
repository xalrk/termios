// A descriptor's path reads back as the guest path, and resolving it prints
// nothing: a release build wrote bind-mount diagnostics to stderr whenever
// the host path contained "minis" (run_kernel_fixes.sh puts the realfs root
// under such a directory and checks iSH's stderr).
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    const char *path = "/tmp/regress_fd_path";
    int fd = open(path, O_CREAT | O_RDWR, 0644);
    check(fd >= 0, "open");
    char link[64], target[PATH_MAX] = {0};
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof target - 1);
    check(n > 0 && strcmp(target, path) == 0, "/proc/self/fd names the guest path");
    char cwd[PATH_MAX];
    check(chdir("/tmp") == 0 && getcwd(cwd, sizeof cwd) && strcmp(cwd, "/tmp") == 0, "getcwd after chdir");
    close(fd);
    unlink(path);
    printf("fd-path: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
