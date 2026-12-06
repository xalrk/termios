// Strings from the guest that do not end within the emulator's buffer: a
// path of PATH_MAX bytes or more fails with ENAMETOOLONG, as Linux's getname
// does, in every system call that takes a path (the emulator said EFAULT);
// an unreadable path still fails with EFAULT. The emulator used to leave
// such a buffer unterminated and read past it, so symlink() stored bytes of
// its own stack in the link. PR_SET_NAME keeps the first 15 bytes of a
// longer name, as on Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

// Checks the result r of a call that took a path of n bytes; errno is
// cleared in the argument list, before the call.
static void one(const char *call, long r, size_t n, int want) {
    int err = errno;
    char what[200];
    snprintf(what, sizeof(what), "%s with a %zu-byte path fails with %s (got %ld, %s)", call, n, strerror(want),
        r, r >= 0 ? "success" : strerror(err));
    check(r == -1 && err == want, what);
}

#define E0(expr) (errno = 0, (long) (expr))

// Every path call below, with path p (and a short existing name ok).
static void path_calls(const char *p, const char *ok, size_t n, int want) {
    char other[64];
    snprintf(other, sizeof(other), "/tmp/regress_long_strings.%d", (int) getpid());
    struct stat st;
    struct statfs sf;
    one("open", E0(open(p, O_RDONLY)), n, want);
    one("openat", E0(openat(AT_FDCWD, p, O_RDONLY)), n, want);
    one("stat", E0(stat(p, &st)), n, want);
    one("lstat", E0(lstat(p, &st)), n, want);
    one("fstatat", E0(fstatat(AT_FDCWD, p, &st, 0)), n, want);
    one("access", E0(access(p, F_OK)), n, want);
    one("faccessat", E0(faccessat(AT_FDCWD, p, F_OK, 0)), n, want);
    one("unlink", E0(unlink(p)), n, want);
    one("rmdir", E0(rmdir(p)), n, want);
    one("mkdir", E0(mkdir(p, 0700)), n, want);
    one("mknod", E0(mknod(p, S_IFIFO | 0600, 0)), n, want);
    one("rename source", E0(rename(p, ok)), n, want);
    one("rename target", E0(rename(ok, p)), n, want);
    one("link source", E0(link(p, other)), n, want);
    one("link target", E0(link(ok, p)), n, want);
    one("symlink target", E0(symlink(p, other)), n, want);
    one("symlink name", E0(symlink(ok, p)), n, want);
    one("readlink", E0(readlink(p, other, 1)), n, want);
    one("chdir", E0(chdir(p)), n, want);
    one("chmod", E0(chmod(p, 0600)), n, want);
    one("chown", E0(chown(p, getuid(), getgid())), n, want);
    one("truncate", E0(truncate(p, 0)), n, want);
    one("utimensat", E0(utimensat(AT_FDCWD, p, NULL, 0)), n, want);
    one("statfs", E0(statfs(p, &sf)), n, want);
    one("execve", E0(execve(p, (char *[]) {(char *) "x", NULL}, (char *[]) {NULL})), n, want);
    int in = inotify_init1(IN_CLOEXEC);
    one("inotify_add_watch", E0(inotify_add_watch(in, p, IN_MODIFY)), n, want);
    close(in);
    unlink(other);
}

int main(void) {
    char what[160], ok[64];
    snprintf(ok, sizeof(ok), "/tmp/regress_long_strings.ok.%d", (int) getpid());
    int okfd = open(ok, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (okfd < 0) {
        printf("open %s: %s\n", ok, strerror(errno));
        return 1;
    }
    close(okfd);
    // Short components (a/a/...) so that only the length of the whole path
    // is in question, not that of a name.
    for (size_t n = 4096; n <= 8192; n += 4096) {
        char *s = malloc(n + 1);
        for (size_t i = 0; i < n; i++)
            s[i] = i % 2 ? '/' : 'a';
        s[n] = '\0';
        path_calls(s, ok, n, ENAMETOOLONG);
        free(s);
    }
    // A path at an address with nothing mapped: EFAULT.
    char *bad = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bad != MAP_FAILED && munmap(bad, 4096) == 0)
        path_calls(bad, ok, 0, EFAULT);
    unlink(ok);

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
