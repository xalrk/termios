#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static char buf[1 << 20];
static void through(const char *name, size_t chunk, size_t total) {
    int p[2]; pipe(p); double t = now(); pid_t c = fork();
    if (c == 0) { close(p[1]); while (read(p[0], buf, sizeof(buf)) > 0) ; _exit(0); }
    close(p[0]);
    for (size_t n = 0; n < total; n += chunk) if (write(p[1], buf, chunk) != (ssize_t) chunk) exit(1);
    close(p[1]); waitpid(c, 0, 0); t = now() - t;
    printf("%-22s %8.1f MB/s %8.0f writes/s\n", name, total / t / 1e6, total / chunk / t);
}
// How the parent waits for the answer: 0 in read, 1 poll, 2 poll with a
// socket beside the pipe, 3 epoll, 4 epoll with a socket beside the pipe.
static const char *const waits[] = {"ping-pong", "ping-pong with poll", "poll and a socket", "ping-pong with epoll", "epoll and a socket"};
static void pingpong(int how, int rounds) {
    int a[2], b[2], s[2]; pipe(a); pipe(b); socketpair(AF_UNIX, SOCK_STREAM, 0, s); pid_t c = fork(); char x = 0;
    if (c == 0) { close(a[1]); close(b[0]); while (read(a[0], &x, 1) == 1) write(b[1], &x, 1); _exit(0); }
    close(a[0]); close(b[1]);
    int ep = epoll_create1(0); struct epoll_event e = {.events = EPOLLIN};
    epoll_ctl(ep, EPOLL_CTL_ADD, b[0], &e);
    if (how == 4) epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &e);
    double t = now();
    for (int i = 0; i < rounds; i++) {
        write(a[1], &x, 1);
        struct pollfd p[2] = {{.fd = b[0], .events = POLLIN}, {.fd = s[0], .events = POLLIN}};
        if (how == 1 || how == 2) poll(p, how, -1);
        if (how >= 3) epoll_wait(ep, &e, 1, -1);
        read(b[0], &x, 1);
    }
    t = now() - t; close(a[1]); waitpid(c, 0, 0); close(ep); close(s[0]); close(s[1]); close(b[0]);
    printf("%-22s %8.1f us a round\n", waits[how], t / rounds * 1e6);
}
static void self(int rounds) {
    int p[2]; pipe(p); double t = now();
    for (int i = 0; i < rounds; i++) { write(p[1], buf, 512); read(p[0], buf, 512); }
    printf("%-22s %8.2f us a pair\n", "own write and read", (now() - t) / rounds * 1e6);
}
static void ask(int rounds) {
    int p[2]; pipe(p); double t = now();
    for (int i = 0; i < rounds; i++) { struct pollfd f = {.fd = p[0], .events = POLLIN}; poll(&f, 1, 0); }
    printf("%-22s %8.2f us a call\n", "poll without waiting", (now() - t) / rounds * 1e6);
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) {
        int n = argc > 2 ? atoi(argv[2]) : 0;
        if (!strcmp(argv[1], "4k")) through("4 KiB writes", 4096, 1024u << 20);
        if (!strcmp(argv[1], "80")) through("80 byte writes", 80, 64u << 20);
        if (!strcmp(argv[1], "clock")) printf("%.0f\n", now() * 1e3);
        if (!strcmp(argv[1], "ping")) pingpong(n, 100000);
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        through("64 KiB writes", 65536, 512u << 20); through("4 KiB writes", 4096, 128u << 20);
        through("80 byte writes", 80, 8u << 20); pingpong(0, 20000); pingpong(1, 20000); self(100000);
        ask(50000); for (int how = 2; how < 5; how++) pingpong(how, 20000);
    }
    return 0;
}
