// execveat from a descriptor, as Linux does it: the descriptor's file
// position is left where it was (iSH read the program through it, so the
// new program found it moved); a script found through a close-on-exec
// descriptor fails with ENOENT, since its /dev/fd/N name is gone in the new
// program (iSH handed that name to the interpreter), and runs when the
// descriptor stays open.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

// In a child: execveat of fd with argv; the exit status, or 100 + errno.
static int run(int fd, char *const argv[]) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execveat_(fd, "", argv, AT_EMPTY_PATH);
        _exit(errno < 100 ? 100 + errno : 99);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(int argc, char **argv) {
    // As the new program: the position of descriptor argv[2].
    if (argc > 2 && strcmp(argv[1], "position") == 0) {
        off_t pos = lseek(atoi(argv[2]), 0, SEEK_CUR);
        return pos == 100 ? 42 : 43;
    }
    // As a script's interpreter.
    if (argc > 1 && strcmp(argv[1], "interpreter") == 0)
        return 42;
    setvbuf(stdout, NULL, _IONBF, 0);
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0)
        return 1;
    self[n] = '\0';
    char what[160];

    int fd = open(self, O_RDONLY);
    lseek(fd, 100, SEEK_SET);
    char fd_name[16];
    snprintf(fd_name, sizeof(fd_name), "%d", fd);
    char *position_argv[] = {"regress_execveat_fd", "position", fd_name, NULL};
    int r = run(fd, position_argv);
    snprintf(what, sizeof(what), "the new program finds the descriptor's position where it was (%d)", r);
    check(r == 42, what);
    check(lseek(fd, 0, SEEK_CUR) == 100, "and so does the caller, which shares it through fork");
    close(fd);

    char script[64];
    snprintf(script, sizeof(script), "/tmp/execveat-fd-%d.sh", (int) getpid());
    FILE *f = fopen(script, "w");
    fprintf(f, "#!%s interpreter\n", self);
    fclose(f);
    chmod(script, 0755);
    char *script_argv[] = {"script", NULL};
    fd = open(script, O_RDONLY | O_CLOEXEC);
    r = run(fd, script_argv);
    snprintf(what, sizeof(what), "a script through a close-on-exec descriptor: ENOENT (%d)", r - 100);
    check(r == 100 + ENOENT, what);
    close(fd);
    fd = open(script, O_RDONLY);
    r = run(fd, script_argv);
    snprintf(what, sizeof(what), "through one that stays open it runs (%d)", r);
    check(r == 42, what);
    close(fd);
    unlink(script);

    printf("execveat-fd: %d failure(s)\n", failures);
    return failures != 0;
}
