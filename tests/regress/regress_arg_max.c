// How much execve takes in argv and envp, as on Linux: a quarter of the
// stack limit for the strings and their pointers together (at most 6 MiB,
// at least 128 KiB), and up to 32 pages in one string. iSH refused more than
// 128 KiB in argv or in envp, where xargs and find -exec + build command
// lines of up to 2 MiB less the environment (musl's and glibc's ARG_MAX).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static char self[4096];

// The child checks what it got: count strings of len bytes in argv (after
// "child" and the count) and in envp.
static int child(int argc, char **argv, char **envp) {
    long want_args = atol(argv[2]);
    long want_envs = atol(argv[3]);
    size_t len = (size_t) atol(argv[4]);
    if (argc != want_args + 5)
        return 2;
    for (int i = 5; i < argc; i++) {
        if (strlen(argv[i]) != len || argv[i][0] != 'a' || argv[i][len - 1] != 'a')
            return 3;
    }
    long envs = 0;
    for (char **e = envp; *e != NULL; e++) {
        if (strncmp(*e, "V", 1) == 0 && strlen(*e) == len)
            envs++;
    }
    return envs == want_envs ? 0 : 4;
}

static char *filled(size_t len, char c) {
    char *s = malloc(len + 1);
    memset(s, c, len);
    s[len] = '\0';
    if (c == 'V')
        s[1] = '=';
    return s;
}

// execve of self with nargs and nenvs strings of len bytes each, under a
// stack limit: the errno of a failed execve, else 0 when the child found
// them all, else 1000 + its exit status.
static int run(long nargs, long nenvs, size_t len, rlim_t stack) {
    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit rl = {stack, stack};
        if (setrlimit(RLIMIT_STACK, &rl) != 0)
            _exit(200);
        char **argv = calloc(nargs + 6, sizeof(char *));
        char **envp = calloc(nenvs + 1, sizeof(char *));
        char n1[32], n2[32], n3[32];
        snprintf(n1, sizeof(n1), "%ld", nargs);
        snprintf(n2, sizeof(n2), "%ld", nenvs);
        snprintf(n3, sizeof(n3), "%zu", len);
        argv[0] = self;
        argv[1] = "child";
        argv[2] = n1;
        argv[3] = n2;
        argv[4] = n3;
        char *a = filled(len, 'a');
        char *v = filled(len, 'V');
        for (long i = 0; i < nargs; i++)
            argv[5 + i] = a;
        for (long i = 0; i < nenvs; i++)
            envp[i] = v;
        execve(self, argv, envp);
        _exit(100 + errno);
    }
    int status;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status))
        return 999;
    int code = WEXITSTATUS(status);
    if (code >= 100 && code < 200)
        return code - 100;
    return code == 0 ? 0 : 1000 + code;
}

int main(int argc, char **argv, char **envp) {
    if (argc > 1 && strcmp(argv[1], "child") == 0)
        return child(argc, argv, envp);
    setvbuf(stdout, NULL, _IONBF, 0);
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        printf("  FAIL  readlink /proc/self/exe\n");
        return 1;
    }
    self[n] = '\0';
    const rlim_t mib = 1024 * 1024;
    char what[160];
    int r;

    // 1 MiB of arguments, and 600 KiB of environment besides.
    r = run(1024, 0, 1023, 8 * mib);
    snprintf(what, sizeof(what), "1 MiB of arguments under an 8 MiB stack limit (%d)", r);
    check(r == 0, what);
    r = run(1024, 600, 1023, 8 * mib);
    snprintf(what, sizeof(what), "and 600 KiB of environment besides (%d)", r);
    check(r == 0, what);
    r = run(0, 1024, 1023, 8 * mib);
    snprintf(what, sizeof(what), "1 MiB of environment (%d)", r);
    check(r == 0, what);
    // Over a quarter of the stack limit: E2BIG.
    r = run(2100, 0, 1023, 8 * mib);
    snprintf(what, sizeof(what), "2.1 MiB of arguments under an 8 MiB limit: E2BIG (%d)", r);
    check(r == E2BIG, what);
    r = run(1100, 1100, 1023, 8 * mib);
    snprintf(what, sizeof(what), "2.2 MiB of arguments and environment: E2BIG (%d)", r);
    check(r == E2BIG, what);
    // A larger stack limit allows more.
    r = run(3000, 0, 1023, 16 * mib);
    snprintf(what, sizeof(what), "3 MiB of arguments under a 16 MiB limit (%d)", r);
    check(r == 0, what);
    // A small one allows a quarter of it, and never less than 128 KiB.
    r = run(200, 0, 1023, 512 * 1024);
    snprintf(what, sizeof(what), "200 KiB of arguments under a 512 KiB limit: E2BIG (%d)", r);
    check(r == E2BIG, what);
    r = run(100, 0, 1023, 256 * 1024);
    snprintf(what, sizeof(what), "100 KiB of arguments under a 256 KiB limit (%d)", r);
    check(r == 0, what);
    // One string: up to 32 pages with its NUL (128 KiB with 4 KiB pages).
    size_t strmax = 32 * (size_t) sysconf(_SC_PAGESIZE);
    r = run(1, 0, strmax - 1, 8 * mib);
    snprintf(what, sizeof(what), "one argument of 32 pages less one byte (%d)", r);
    check(r == 0, what);
    r = run(1, 0, strmax, 8 * mib);
    snprintf(what, sizeof(what), "one argument of 32 pages: E2BIG (%d)", r);
    check(r == E2BIG, what);
    r = run(0, 1, strmax, 8 * mib);
    snprintf(what, sizeof(what), "one variable of 32 pages: E2BIG (%d)", r);
    check(r == E2BIG, what);

    printf("arg-max: %d failure(s)\n", failures);
    return failures != 0;
}
