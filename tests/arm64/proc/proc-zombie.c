// A zombie (an exited child not yet waited for) appears in /proc as on
// Linux: listed in /proc, /proc/PID/stat and status readable with state Z,
// its name and parent; the directory goes once the parent reaps it.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int read_file(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    ssize_t n = read(fd, buf, size - 1);
    int err = errno;
    close(fd);
    if (n < 0)
        return -err;
    buf[n] = '\0';
    return (int) n;
}

static int listed(pid_t pid) {
    DIR *d = opendir("/proc");
    if (d == NULL)
        return 0;
    char name[16];
    snprintf(name, sizeof(name), "%d", pid);
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, name) == 0)
            found = 1;
    closedir(d);
    return found;
}

int main(void) {
    pid_t child = fork();
    if (child == 0) {
        prctl(PR_SET_NAME, "zombiechild");
        _exit(7);
    }
    char path[64], buf[4096];
    // Wait until it has exited (state Z), without reaping it.
    char state = '?';
    for (int i = 0; i < 300 && state != 'Z'; i++) {
        snprintf(path, sizeof(path), "/proc/%d/stat", child);
        int n = read_file(path, buf, sizeof(buf));
        char *close_paren = n > 0 ? strrchr(buf, ')') : NULL;
        if (close_paren != NULL && close_paren[1] == ' ')
            state = close_paren[2];
        if (state != 'Z') {
            struct timespec ts = {0, 10000000};
            nanosleep(&ts, NULL);
        }
    }
    CHECK(state == 'Z', "stat state %c, want Z", state);
    snprintf(path, sizeof(path), "/proc/%d/stat", child);
    int n = read_file(path, buf, sizeof(buf));
    CHECK(n > 0, "read stat: %s", strerror(-n));
    int pid = 0, ppid = 0;
    char comm[64] = "";
    char st = 0;
    if (n > 0)
        sscanf(buf, "%d (%63[^)]) %c %d", &pid, comm, &st, &ppid);
    printf("stat: pid %s, name %s, state %c, ppid %s\n", pid == child ? "matches" : "differs", comm, st,
           ppid == getpid() ? "matches" : "differs");
    CHECK(pid == child && strcmp(comm, "zombiechild") == 0 && st == 'Z' && ppid == getpid(), "stat: %s", buf);

    snprintf(path, sizeof(path), "/proc/%d/status", child);
    n = read_file(path, buf, sizeof(buf));
    CHECK(n > 0, "read status: %s", strerror(-n));
    char line[256];
    snprintf(line, sizeof(line), "PPid:\t%d\n", getpid());
    CHECK(n > 0 && strstr(buf, "Name:\tzombiechild\n") && strstr(buf, "State:\tZ (zombie)\n") && strstr(buf, line),
          "status:\n%s", buf);
    printf("status: State line %s\n", n > 0 && strstr(buf, "State:\tZ (zombie)\n") ? "Z (zombie)" : "missing");
    CHECK(n <= 0 || strstr(buf, "VmSize:") == NULL, "a zombie has no VmSize");

    CHECK(listed(child), "zombie not listed in /proc");
    printf("listed in /proc: %s\n", listed(child) ? "yes" : "no");

    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7, "waitpid");
    snprintf(path, sizeof(path), "/proc/%d/stat", child);
    n = read_file(path, buf, sizeof(buf));
    printf("after reaping: %s\n", n == -ENOENT ? "ENOENT" : n == -ESRCH ? "ESRCH" : "readable");
    CHECK(n == -ENOENT, "after reaping: %d", n);
    CHECK(!listed(child), "reaped child still listed");
    if (failures) {
        printf("proc-zombie-failed %d\n", failures);
        return 1;
    }
    printf("proc-zombie-ok\n");
    return 0;
}
