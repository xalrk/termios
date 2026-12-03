// Creating, removing or renaming an entry needs write permission on its
// directory, and opening a file for reading and writing needs both
// permissions, as on Linux. A user other than root could create files in
// /etc, and open a read-only file for writing. Run as root, the fixture
// switches to uid and gid 1000 in a child; run as another user, it uses a
// directory it made read-only for itself.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR_ "/tmp/regress_parent_write"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void fails_with(int rc, int err, const char *what) {
    check(rc == -1 && errno == err, what);
}

static void cleanup(void) {
    chmod(DIR_, 0755);
    unlink(DIR_ "/file");
    unlink(DIR_ "/sub/own");
    unlink(DIR_ "/sub/own2");
    rmdir(DIR_ "/sub");
    rmdir(DIR_);
}

static void as_user(void) {
    errno = 0;
    fails_with(open(DIR_ "/new", O_WRONLY | O_CREAT, 0644), EACCES, "create a file: EACCES");
    fails_with(mkdir(DIR_ "/newdir", 0755), EACCES, "mkdir: EACCES");
    fails_with(symlink("file", DIR_ "/newlink"), EACCES, "symlink: EACCES");
    fails_with(mkfifo(DIR_ "/fifo", 0644), EACCES, "mkfifo: EACCES");
    fails_with(unlink(DIR_ "/file"), EACCES, "unlink: EACCES");
    fails_with(rmdir(DIR_ "/sub"), EACCES, "rmdir: EACCES");
    fails_with(rename(DIR_ "/file", DIR_ "/sub/file"), EACCES, "rename out of the directory: EACCES");
    // The entry is looked up before the permission check.
    fails_with(mkdir(DIR_ "/sub", 0755), EEXIST, "mkdir of an existing directory: EEXIST");
    fails_with(unlink(DIR_ "/missing"), ENOENT, "unlink of a missing file: ENOENT");
    int fd = open(DIR_ "/file", O_RDONLY | O_CREAT, 0644);
    check(fd >= 0, "O_CREAT opens an existing file");
    if (fd >= 0)
        close(fd);
    fails_with(open(DIR_ "/file", O_RDWR), EACCES, "O_RDWR of a read-only file: EACCES");
    // In a writable directory the same calls work, and a new file opens
    // for writing whatever mode it is created with.
    fd = open(DIR_ "/sub/own", O_WRONLY | O_CREAT | O_EXCL, 0444);
    check(fd >= 0, "create a read-only file for writing in a writable directory");
    if (fd >= 0)
        close(fd);
    fails_with(rename(DIR_ "/sub/own", DIR_ "/own"), EACCES, "rename into the directory: EACCES");
    check(rename(DIR_ "/sub/own", DIR_ "/sub/own2") == 0, "rename in a writable directory");
    check(unlink(DIR_ "/sub/own2") == 0, "unlink in a writable directory");
}

int main(void) {
    cleanup();
    int fd;
    if (mkdir(DIR_, 0755) != 0 || mkdir(DIR_ "/sub", 0777) != 0 || chmod(DIR_ "/sub", 0777) != 0 ||
            (fd = open(DIR_ "/file", O_WRONLY | O_CREAT, 0444)) < 0) {
        perror("setup");
        return 2;
    }
    close(fd);
    chmod(DIR_ "/file", 0444);
    chmod(DIR_, 0555);
    if (geteuid() == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            if (setgid(1000) != 0 || setuid(1000) != 0) {
                perror("setuid");
                _exit(2);
            }
            as_user();
            fflush(stdout);
            _exit(failures ? 1 : 0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "checks as uid 1000");
    } else {
        as_user();
    }
    cleanup();
    printf("parent-write: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
