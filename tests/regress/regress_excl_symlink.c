// open with O_CREAT and O_EXCL on a name that is a symbolic link fails with
// EEXIST, wherever the link points, as on Linux; iSH followed the link and
// created its target (a dangling link) or failed with EEXIST only because
// the target existed. Lock files (git's index.lock) rely on this. Without
// O_EXCL, O_CREAT still creates the target of a dangling link.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(int argc, char **argv) {
    const char *base = argc > 1 ? argv[1] : "/tmp";
    char dir[256], path[512], target[512];
    snprintf(dir, sizeof(dir), "%s/excl-symlink-%d", base, (int) getpid());
    if (mkdir(dir, 0755) != 0) {
        printf("  FAIL  mkdir %s: %s\n", dir, strerror(errno));
        return 1;
    }
    if (chdir(dir) != 0)
        return 1;

    // A dangling link.
    symlink("missing", "dangling");
    errno = 0;
    int fd = open("dangling", O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd < 0 && errno == EEXIST, "O_CREAT|O_EXCL on a dangling link: EEXIST");
    struct stat st;
    check(lstat("missing", &st) < 0 && errno == ENOENT, "and its target is not created");
    if (fd >= 0)
        close(fd);

    // A link to a file and to a directory.
    close(open("file", O_CREAT | O_WRONLY, 0644));
    symlink("file", "tofile");
    mkdir("subdir", 0755);
    symlink("subdir", "todir");
    errno = 0;
    fd = open("tofile", O_CREAT | O_EXCL | O_RDWR, 0644);
    check(fd < 0 && errno == EEXIST, "O_CREAT|O_EXCL on a link to a file: EEXIST");
    errno = 0;
    fd = open("todir", O_CREAT | O_EXCL | O_RDWR, 0644);
    check(fd < 0 && errno == EEXIST, "O_CREAT|O_EXCL on a link to a directory: EEXIST");
    // Through a directory descriptor, and with an absolute path.
    int dfd = open(".", O_RDONLY | O_DIRECTORY);
    errno = 0;
    fd = openat(dfd, "dangling", O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd < 0 && errno == EEXIST, "openat O_CREAT|O_EXCL on a dangling link: EEXIST");
    snprintf(path, sizeof(path), "%s/dangling", dir);
    errno = 0;
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd < 0 && errno == EEXIST, "the same by its absolute path");
    // A link in the middle of the path is followed.
    errno = 0;
    fd = open("todir/new", O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd >= 0, "a link before the last name is followed");
    if (fd >= 0)
        close(fd);
    check(lstat("subdir/new", &st) == 0 && S_ISREG(st.st_mode), "and the file is made in its target");

    // Without O_EXCL the target of a dangling link is created.
    fd = open("dangling", O_CREAT | O_WRONLY, 0644);
    check(fd >= 0, "O_CREAT alone on a dangling link opens");
    if (fd >= 0)
        close(fd);
    check(lstat("missing", &st) == 0 && S_ISREG(st.st_mode), "and creates its target");
    // A plain new name still works, and twice is EEXIST.
    fd = open("plain", O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd >= 0, "O_CREAT|O_EXCL of a new name");
    if (fd >= 0)
        close(fd);
    errno = 0;
    fd = open("plain", O_CREAT | O_EXCL | O_WRONLY, 0644);
    check(fd < 0 && errno == EEXIST, "and of the same name again: EEXIST");

    unlink("plain");
    unlink("missing");
    unlink("dangling");
    unlink("tofile");
    unlink("todir");
    unlink("file");
    unlink("subdir/new");
    rmdir("subdir");
    close(dfd);
    snprintf(target, sizeof(target), "%s", dir);
    chdir("/");
    rmdir(target);
    printf("excl-symlink: %d failure(s)\n", failures);
    return failures != 0;
}
