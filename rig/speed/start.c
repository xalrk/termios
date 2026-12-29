// Times program starts and calls on files. start DIR [NAME COUNT [ROUNDS]]
// Prints "name microseconds-per-operation". With NAME only that one runs, for
// strace and perf. Runs as user 1000 when started by root.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char *deep, *deep_file, *deep_missing;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}
static void die(const char *what) { perror(what); exit(1); }
static void reap(pid_t pid) {
    int status;
    if (pid < 0) die("fork");
    if (waitpid(pid, &status, 0) < 0 || status != 0) { fprintf(stderr, "child: %d\n", status); exit(1); }
}
static void run(char **argv) {
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        dup2(null, 0); dup2(null, 1);
        execv(argv[0], argv);
        _exit(127);
    }
    reap(pid);
}
static void t_fork(int n) { while (n--) { pid_t p = fork(); if (p == 0) _exit(0); reap(p); } }
static char *heap;
static void t_fork_big(int n) {
    if (heap == NULL) { heap = malloc(64 << 20); memset(heap, 1, 64 << 20); }
    t_fork(n);
}
static void t_exec_static(int n) { while (n--) run((char *[]) {"/speed/true_static", NULL}); }
static void t_exec_dynamic(int n) { while (n--) run((char *[]) {"/bin/true", NULL}); }
static void sh(const char *script, int n) {
    char count[16];
    snprintf(count, sizeof(count), "%d", n);
    run((char *[]) {"/bin/sh", "-c", (char *) script, "sh", count, NULL});
}
static void t_pipeline(int n) { sh("i=0; while [ $i -lt $1 ]; do echo abc | tr a b | cat > /dev/null; i=$((i+1)); done", n); }
static void t_loop(int n) { sh("i=0; while [ $i -lt $1 ]; do /bin/true; i=$((i+1)); done", n); }
static void open_one(const char *path) {
    char b[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0 || read(fd, b, sizeof(b)) < 0) die(path);
    close(fd);
}
static void t_open1(int n) { while (n--) open_one("f"); }
static void t_open8(int n) { while (n--) open_one(deep_file); }
static void t_stat1(int n) { struct stat s; while (n--) if (stat("f", &s)) die("f"); }
static void t_stat8(int n) { struct stat s; while (n--) if (stat(deep_file, &s)) die("deep"); }
static void t_miss1(int n) { struct stat s; while (n--) if (!stat("none", &s)) die("none"); }
static void t_miss8(int n) { struct stat s; while (n--) if (!stat(deep_missing, &s)) die("none"); }
static void t_list(int n) {
    while (n--) {
        DIR *d = opendir("many");
        struct dirent *e;
        struct stat s;
        int count = 0;
        while ((e = readdir(d)) != NULL) { if (fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW)) die("list"); count++; }
        closedir(d);
        if (count != 2002) { fprintf(stderr, "list: %d\n", count); exit(1); }
    }
}
static void name(char *b, int i) { sprintf(b, "new/n%d", i); }
static void t_create(int n) { char b[40]; for (int i = 0; i < n; i++) { name(b, i); int fd = open(b, O_CREAT | O_EXCL | O_WRONLY, 0644); if (fd < 0) die("create"); close(fd); } }
static void t_unlink(int n) { char b[40]; for (int i = 0; i < n; i++) { name(b, i); if (unlink(b)) die("unlink"); } }
static void t_git(int n) { while (n--) run((char *[]) {"/usr/bin/git", "-C", "/speed/repo", "status", "--porcelain", NULL}); }
static void t_python(int n) { while (n--) run((char *[]) {"/usr/bin/python3", "-c", "pass", NULL}); }
static void t_node(int n) { while (n--) run((char *[]) {"/usr/bin/node", "-e", "0", NULL}); }

static struct { const char *name; void (*f)(int); int count; } tests[] = {
    {"fork", t_fork, 300}, {"fork_64M", t_fork_big, 50}, {"exec_static", t_exec_static, 200},
    {"exec_dynamic", t_exec_dynamic, 200}, {"sh_loop", t_loop, 200}, {"sh_pipeline", t_pipeline, 100},
    {"open_depth1", t_open1, 5000}, {"open_depth8", t_open8, 5000}, {"stat_depth1", t_stat1, 10000},
    {"stat_depth8", t_stat8, 10000}, {"miss_depth1", t_miss1, 10000}, {"miss_depth8", t_miss8, 10000},
    {"list_2000", t_list, 3}, {"create", t_create, 2000}, {"unlink", t_unlink, 2000},
    {"git_status", t_git, 3}, {"python3", t_python, 3}, {"node", t_node, 1},
};

int main(int argc, char **argv) {
    const char *only = argc > 2 ? argv[2] : NULL;
    if (argc < 2) return 2;
    umask(022);
    mkdir(argv[1], 0755);
    if (getuid() == 0) {
        if (chown(argv[1], 1000, 1000) || setgid(1000) || setuid(1000)) die("user");
    }
    setenv("HOME", argv[1], 1);
    setenv("GIT_CONFIG_COUNT", "1", 1); setenv("GIT_CONFIG_KEY_0", "safe.directory", 1); setenv("GIT_CONFIG_VALUE_0", "*", 1);
    setenv("GIT_OPTIONAL_LOCKS", "0", 1);
    if (chdir(argv[1])) die(argv[1]);
    char path[4096];
    strcpy(path, argv[1]);
    mkdir("many", 0755); mkdir("new", 0755);
    for (int i = 0; i < 7; i++) { strcat(path, "/dir"); mkdir(path, 0755); }
    deep = strdup(path);
    strcat(path, "/f"); deep_file = strdup(path);
    strcat(path, "none"); deep_missing = strdup(path);
    close(open(deep_file, O_CREAT | O_WRONLY, 0644));
    close(open("f", O_CREAT | O_WRONLY, 0644));
    for (int i = 0; i < 2000; i++) { sprintf(path, "many/file%d", i); int fd = open(path, O_CREAT | O_WRONLY, 0644); if (fd < 0) die(path); close(fd); }
    for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
        if (only != NULL && strcmp(only, tests[i].name) != 0) continue;
        int n = only != NULL ? atoi(argv[3]) : tests[i].count;
        if (only != NULL && strcmp(only, "unlink") == 0) t_create(n);
        if (n > 0) tests[i].f(only == NULL && tests[i].count > 10 ? n / 10 : n > 1 ? 1 : n); // warm
        if (n > 0 && strcmp(tests[i].name, "create") == 0) t_unlink(only == NULL ? n / 10 : 1);
        if (n > 0 && strcmp(tests[i].name, "unlink") == 0) t_create(only == NULL ? n / 10 : 1);
        double start = now();
        tests[i].f(n);
        printf("%s %.2f\n", tests[i].name, (now() - start) / (n ? n : 1));
        fflush(stdout);
        if (only != NULL && strcmp(only, "create") == 0) t_unlink(n);
    }
    return 0;
}
