// Cost of the inotify hooks on hot VFS paths. Prints the median time per
// operation of several rounds for each workload.
//
//   bench DIR none       no watch anywhere (the fast path)
//   bench DIR other      a watch on another directory of the same filesystem
//   bench DIR here       a watch on DIR itself, read by nobody (queue merges)
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 5

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static int cmp(const void *a, const void *b) {
    double x = *(const double *) a, y = *(const double *) b;
    return x < y ? -1 : x > y;
}

static char dir[512];

static void w_write(int n) {
    char path[600];
    snprintf(path, sizeof(path), "%s/w", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    for (int i = 0; i < n; i++)
        if (write(fd, "x", 1) != 1)
            abort();
    close(fd);
}

static void w_read(int n) {
    char path[600], c;
    snprintf(path, sizeof(path), "%s/w", dir);
    int fd = open(path, O_RDONLY);
    for (int i = 0; i < n; i++)
        if (read(fd, &c, 1) != 1)
            abort();
    close(fd);
}

static void w_open(int n) {
    char path[600];
    snprintf(path, sizeof(path), "%s/w", dir);
    for (int i = 0; i < n; i++)
        close(open(path, O_RDONLY));
}

static void w_stat(int n) {
    char path[600];
    struct stat st;
    snprintf(path, sizeof(path), "%s/w", dir);
    for (int i = 0; i < n; i++)
        stat(path, &st);
}

static void w_create(int n) {
    char path[600];
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s/c%d", dir, i);
        close(open(path, O_WRONLY | O_CREAT, 0644));
        unlink(path);
    }
}

static void run(const char *name, void (*fn)(int), int n) {
    double t[ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        double start = now_ns();
        fn(n);
        t[r] = (now_ns() - start) / n;
    }
    qsort(t, ROUNDS, sizeof(t[0]), cmp);
    printf("%-8s %9.0f ns/op\n", name, t[ROUNDS / 2]);
}

int main(int argc, char **argv) {
    if (argc < 3)
        return 2;
    snprintf(dir, sizeof(dir), "%s/bench-%d", argv[1], (int) getpid());
    char other[600];
    snprintf(other, sizeof(other), "%s-other", dir);
    mkdir(dir, 0755);
    mkdir(other, 0755);
    int ifd = inotify_init1(IN_NONBLOCK);
    if (strcmp(argv[2], "other") == 0)
        inotify_add_watch(ifd, other, IN_ALL_EVENTS);
    else if (strcmp(argv[2], "here") == 0)
        inotify_add_watch(ifd, dir, IN_ALL_EVENTS);
    run("write", w_write, 20000);
    run("read", w_read, 20000);
    run("open", w_open, 5000);
    run("stat", w_stat, 10000);
    run("create", w_create, 1000);
    close(ifd);
    char path[700];
    snprintf(path, sizeof(path), "%s/w", dir);
    unlink(path);
    rmdir(dir);
    rmdir(other);
    return 0;
}
