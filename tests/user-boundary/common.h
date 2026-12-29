// Shared by the user-boundary fixtures: checks that print one line each and
// count failures, and the drop to an ordinary user.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void check(const char *name, int ok, const char *detail) {
    printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", name, detail ? ": " : "", detail ? detail : "");
    if (!ok)
        failures++;
}

// The call failed with errno want (0: the call succeeded).
static void expect(const char *name, int ret, int want) {
    char detail[128];
    int got = ret < 0 ? errno : 0;
    snprintf(detail, sizeof(detail), "got %s, want %s", got ? strerror(got) : "success",
            want ? strerror(want) : "success");
    check(name, got == want, got == want ? NULL : detail);
}

// Becomes uid:gid with the supplementary groups given, as login would.
static void become(uid_t uid, gid_t gid, int ngroups, const gid_t *groups) {
    if (setgroups(ngroups, groups) < 0 || setresgid(gid, gid, gid) < 0 || setresuid(uid, uid, uid) < 0) {
        perror("become");
        exit(2);
    }
}

static mode_t mode_of(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_mode & 07777 : (mode_t) -1;
}

static uid_t owner_of(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_uid : (uid_t) -1;
}

static off_t size_of(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_size : -1;
}

static int write_file(const char *path, const char *text, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, text, strlen(text));
    close(fd);
    return n == (ssize_t) strlen(text) ? 0 : -1;
}
