// execveat: a program run from a descriptor (AT_EMPTY_PATH, which musl's
// and glibc's fexecve use), from a path relative to a directory descriptor,
// and refused for a symbolic link with AT_SYMLINK_NOFOLLOW. iSH ran
// execveat as execve, taking the descriptor for a path: fexecve failed with
// EFAULT. Also the execve of /proc/self/fd/N that fexecve falls back to.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif

extern char **environ;
static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long execveat_(int dirfd, const char *path, char *const argv[], int flags) {
    return syscall(SYS_execveat, dirfd, path, argv, environ, flags);
}

static char *child_argv[] = {"regress_execveat", "child", NULL};

// Runs how in a child: 1 when the child became this program again (it
// exits with 42), else prints the errno the call failed with.
static int runs(const char *what, int how, int fd, const char *path) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (how == 0)
            execveat_(fd, path, child_argv, AT_EMPTY_PATH);
        else if (how == 1)
            fexecve(fd, child_argv, environ);
        else if (how == 2)
            execveat_(fd, path, child_argv, 0);
        else
            execve(path, child_argv, environ);
        _exit(errno < 100 ? 100 + errno : 99);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 42;
    if (!ok && WIFEXITED(status) && WEXITSTATUS(status) > 100)
        printf("    %s: errno %d\n", what, WEXITSTATUS(status) - 100);
    check(ok, what);
    return ok;
}

static void fails(const char *what, long res, int expected) {
    int err = res < 0 ? errno : 0;
    if (res >= 0 || err != expected)
        printf("    %s: %ld, errno %d (want %d)\n", what, res, err, expected);
    check(res < 0 && err == expected, what);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "child") == 0)
        return 42;
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *self = argv[0];
    if (self[0] != '/') {
        printf("run with an absolute path\n");
        return 2;
    }
    char dir_buf[4096], base_buf[4096];
    snprintf(dir_buf, sizeof(dir_buf), "%s", self);
    snprintf(base_buf, sizeof(base_buf), "%s", self);
    const char *dir = dirname(dir_buf), *base = basename(base_buf);

    int fd = open(self, O_RDONLY | O_CLOEXEC);
    int path_fd = open(self, O_PATH | O_CLOEXEC);
    int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || path_fd < 0 || dir_fd < 0) {
        printf("open: %s\n", strerror(errno));
        return 2;
    }
    runs("execveat(fd, \"\", AT_EMPTY_PATH) runs the program", 0, fd, "");
    runs("fexecve runs the program", 1, fd, NULL);
    runs("execveat of an O_PATH descriptor runs the program", 0, path_fd, "");
    runs("execveat(dirfd, name, 0) runs the program", 2, dir_fd, base);
    runs("execveat(AT_FDCWD, absolute path, 0) runs the program", 2, AT_FDCWD, self);
    char proc_path[64];
    int plain_fd = open(self, O_RDONLY);
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", plain_fd);
    if (access("/proc/self/fd", F_OK) == 0)
        runs("execve of /proc/self/fd/N runs the program", 3, -1, proc_path);
    else
        printf("  note: no /proc here; the /proc/self/fd/N case did not run\n");
    close(plain_fd);

    char link_path[4200];
    snprintf(link_path, sizeof(link_path), "/tmp/regress-execveat-link-%d", (int) getpid());
    unlink(link_path);
    int linked = symlink(self, link_path) == 0;
    check(linked, "symlink");
    if (linked) {
        runs("execveat through a symbolic link runs the program", 2, AT_FDCWD, link_path);
        fails("execveat with AT_SYMLINK_NOFOLLOW of a symbolic link: ELOOP",
                execveat_(AT_FDCWD, link_path, child_argv, AT_SYMLINK_NOFOLLOW), ELOOP);
        unlink(link_path);
    }
    fails("execveat with an unknown flag: EINVAL",
            execveat_(fd, "", child_argv, AT_EMPTY_PATH | 0x4), EINVAL);
    fails("execveat of \"\" without AT_EMPTY_PATH: ENOENT", execveat_(fd, "", child_argv, 0), ENOENT);
    fails("execveat of a closed descriptor: EBADF",
            execveat_(9999, "", child_argv, AT_EMPTY_PATH), EBADF);
    fails("execveat of a directory descriptor: EACCES",
            execveat_(dir_fd, "", child_argv, AT_EMPTY_PATH), EACCES);
    printf("execveat: %d failure(s)\n", failures);
    return failures != 0;
}
