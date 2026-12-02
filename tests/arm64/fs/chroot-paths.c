// Paths inside a chroot are shown from its root, as on Linux: getcwd(2),
// /proc/self/cwd, /proc/self/exe, /proc/self/fd/N and the file names in
// /proc/self/maps. A directory outside the root is shown as Linux shows it:
// getcwd prefixes "(unreachable)", /proc links give its full path. git and
// Go refuse to work in a chroot that shows its own prefix.
//
//   chroot-paths DIR        (as root) DIR: an absolute path for the chroot
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static const char *root_dir;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %d: %s (errno %s)\n", __LINE__, #cond, strerror(errno)); failures++; } } while (0)

static void expect_link(int procfd, const char *name, const char *want) {
    char buf[4096];
    ssize_t n = readlinkat(procfd, name, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    printf("  %s -> %s\n", name, n >= 0 ? buf : strerror(errno));
    if (n < 0 || strcmp(buf, want) != 0) {
        printf("FAIL: %s is %s, want %s\n", name, buf, want);
        failures++;
    }
}

static void expect_cwd(const char *want) {
    char buf[4096];
    long n = syscall(SYS_getcwd, buf, sizeof(buf));
    printf("  getcwd -> %s\n", n > 0 ? buf : strerror(errno));
    if (n <= 0 || strcmp(buf, want) != 0) {
        printf("FAIL: getcwd is %s, want %s\n", n > 0 ? buf : "(error)", want);
        failures++;
    }
}

// /proc/self/maps names files from the root, and no line has the prefix.
static void expect_maps(int procfd, const char *must_have) {
    int fd = openat(procfd, "maps", O_RDONLY);
    CHECK(fd >= 0);
    static char maps[1 << 16];
    ssize_t n = fd >= 0 ? read(fd, maps, sizeof(maps) - 1) : -1;
    maps[n > 0 ? n : 0] = '\0';
    close(fd);
    bool found = false;
    for (char *line = strtok(maps, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        char *path = strchr(line, '/');
        if (path == NULL)
            continue;
        if (strncmp(path, root_dir, strlen(root_dir)) == 0) {
            printf("FAIL: maps shows the chroot's prefix: %s\n", line);
            failures++;
        }
        if (must_have != NULL && strcmp(path, must_have) == 0)
            found = true;
    }
    if (must_have != NULL && !found) {
        printf("FAIL: maps has no %s\n", must_have);
        failures++;
    }
}

static int copy(const char *from, const char *to) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (in < 0 || out < 0)
        return -1;
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            return -1;
    close(in);
    close(out);
    return n < 0 ? -1 : 0;
}

// Runs inside the chroot after exec: argv[2] the /proc/PID descriptor,
// argv[3] a descriptor of the outside root, argv[4] the chroot's path.
static int inner(int procfd, int outside) {
    printf("inside, after exec:\n");
    expect_cwd("/sub");
    expect_link(procfd, "exe", "/prog");
    expect_link(procfd, "cwd", "/sub");
    expect_maps(procfd, "/prog");
    int fd = open("/sub/file", O_RDONLY);
    CHECK(fd >= 0);
    char name[32];
    snprintf(name, sizeof(name), "fd/%d", fd);
    expect_link(procfd, name, "/sub/file");
    close(fd);
    // A directory outside the root.
    CHECK(fchdir(outside) == 0);
    printf("outside the root:\n");
    expect_cwd("(unreachable)/");
    expect_link(procfd, "cwd", "/");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 5 && strcmp(argv[1], "inner") == 0) {
        root_dir = argv[4];
        return inner(atoi(argv[2]), atoi(argv[3]));
    }
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: chroot-paths /ABSOLUTE/DIR\n");
        return 2;
    }
    root_dir = argv[1];
    char path[4096];
    mkdir(root_dir, 0755);
    snprintf(path, sizeof(path), "%s/sub", root_dir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/sub/file", root_dir);
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(f >= 0);
    close(f);
    snprintf(path, sizeof(path), "%s/prog", root_dir);
    CHECK(copy("/proc/self/exe", path) == 0);
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    self[n > 0 ? n : 0] = '\0';

    pid_t pid = fork();
    if (pid == 0) {
        int procfd = open("/proc/self", O_RDONLY | O_DIRECTORY);
        int outside = open("/", O_RDONLY | O_DIRECTORY);
        if (procfd < 0 || outside < 0 || chroot(root_dir) < 0 || chdir("/sub") < 0) {
            printf("FAIL: chroot: %s\n", strerror(errno));
            _exit(1);
        }
        printf("inside, before exec:\n");
        expect_cwd("/sub");
        expect_link(procfd, "cwd", "/sub");
        // This program's own file lies outside the root: its full path.
        expect_link(procfd, "exe", self);
        expect_maps(procfd, NULL);
        if (failures)
            _exit(1);
        char p[16], o[16];
        snprintf(p, sizeof(p), "%d", procfd);
        snprintf(o, sizeof(o), "%d", outside);
        execl("/prog", "/prog", "inner", p, o, root_dir, (char *) NULL);
        printf("FAIL: exec /prog: %s\n", strerror(errno));
        _exit(1);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("FAIL: the chrooted process: status %#x\n", status);
        failures++;
    }
    if (failures) {
        printf("chroot-paths-failed\n");
        return 1;
    }
    printf("chroot-paths-ok\n");
    return 0;
}
