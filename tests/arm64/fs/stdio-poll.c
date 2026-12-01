// Readiness of inherited stdio that is not a pipe or terminal: stdin from
// /dev/null or a regular file, stdout/stderr redirected to a regular file.
// Linux poll/select/ppoll/pselect report such files ready for reading and
// writing at once (they have no poll operation), and epoll_ctl ADD refuses
// them with EPERM. Language runtimes depend on this at startup: the Rust
// standard library polls fds 0-2 with no events and aborts on an error.
//
// Run with stdout redirected to a file; the report goes there and is
// compared byte for byte with a native run. Exit status 0 only if every
// check behaved as on Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { failures++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// Files without a poll operation: regular files, directories and the
// memory devices (/dev/null is char 1:3, /dev/zero 1:5, /dev/full 1:7).
static int always_ready(int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0)
        return 0;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))
        return 1;
    return S_ISCHR(st.st_mode) && major(st.st_rdev) == 1;
}

static const char *kind(int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0)
        return "closed";
    if (S_ISREG(st.st_mode)) return "file";
    if (S_ISFIFO(st.st_mode)) return "pipe";
    if (S_ISCHR(st.st_mode)) return major(st.st_rdev) == 1 ? "null" : "chr";
    if (S_ISSOCK(st.st_mode)) return "socket";
    return "other";
}

// The check the Rust runtime performs before main.
static void std_fds_no_events(void) {
    struct pollfd p[3] = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}};
    int r = poll(p, 3, 0);
    // With no events requested only POLLHUP (a pipe whose writer has gone)
    // may be reported; POLLNVAL or an error is what makes the runtime abort.
    int unexpected = (p[0].revents | p[1].revents | p[2].revents) & ~POLLHUP;
    CHECK(r >= 0 && !unexpected, "poll(fds 0-2, no events, 0) = %d errno %d revents %#x %#x %#x",
          r, r < 0 ? errno : 0, p[0].revents, p[1].revents, p[2].revents);
}

static void std_fds_ready(void) {
    for (int fd = 0; fd < 3; fd++) {
        if (!always_ready(fd))
            continue;
        struct pollfd p = {fd, POLLIN | POLLOUT, 0};
        double start = now_ms();
        int r = poll(&p, 1, 5000);
        double took = now_ms() - start;
        CHECK(r == 1 && p.revents == (POLLIN | POLLOUT),
              "poll(fd %d %s, IN|OUT, 5000) = %d revents %#x", fd, kind(fd), r, p.revents);
        CHECK(took < 1000, "poll(fd %d) waited %.0f ms", fd, took);

        p.revents = 0;
        struct timespec ts = {5, 0};
        r = ppoll(&p, 1, &ts, NULL);
        CHECK(r == 1 && p.revents == (POLLIN | POLLOUT),
              "ppoll(fd %d %s) = %d revents %#x", fd, kind(fd), r, p.revents);

        fd_set rd, wr;
        FD_ZERO(&rd); FD_ZERO(&wr);
        FD_SET(fd, &rd); FD_SET(fd, &wr);
        struct timeval tv = {5, 0};
        r = select(fd + 1, &rd, &wr, NULL, &tv);
        CHECK(r == 2 && FD_ISSET(fd, &rd) && FD_ISSET(fd, &wr),
              "select(fd %d %s) = %d", fd, kind(fd), r);

        FD_ZERO(&rd); FD_ZERO(&wr);
        FD_SET(fd, &rd); FD_SET(fd, &wr);
        sigset_t mask;
        sigemptyset(&mask);
        r = pselect(fd + 1, &rd, &wr, NULL, &ts, &mask);
        CHECK(r == 2 && FD_ISSET(fd, &rd) && FD_ISSET(fd, &wr),
              "pselect(fd %d %s) = %d", fd, kind(fd), r);

        int ep = epoll_create1(0);
        struct epoll_event ev = {.events = EPOLLIN};
        r = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
        CHECK(r == -1 && errno == EPERM, "epoll_ctl(ADD fd %d %s) = %d errno %d", fd, kind(fd), r,
              r < 0 ? errno : 0);
        close(ep);
    }
}

// An always-ready fd next to an empty pipe: poll returns at once, the
// pipe stays quiet; the pipe alone times out after the requested time.
static void mixed_with_pipe(void) {
    int pipefd[2];
    if (pipe(pipefd) < 0) { CHECK(0, "pipe: %s", strerror(errno)); return; }
    int ready_fd = -1;
    for (int fd = 0; fd < 3; fd++)
        if (always_ready(fd)) { ready_fd = fd; break; }
    if (ready_fd >= 0) {
        struct pollfd p[2] = {{pipefd[0], POLLIN, 0}, {ready_fd, POLLOUT, 0}};
        double start = now_ms();
        int r = poll(p, 2, 3000);
        double took = now_ms() - start;
        CHECK(r == 1 && p[0].revents == 0 && p[1].revents == POLLOUT,
              "poll(empty pipe, fd %d) = %d revents %#x %#x", ready_fd, r, p[0].revents, p[1].revents);
        CHECK(took < 1000, "mixed poll waited %.0f ms", took);
    }

    struct pollfd q = {pipefd[0], POLLIN, 0};
    double start = now_ms();
    int r = poll(&q, 1, 200);
    double took = now_ms() - start;
    CHECK(r == 0 && q.revents == 0, "poll(empty pipe, 200) = %d revents %#x", r, q.revents);
    CHECK(took >= 150 && took < 2000, "poll(empty pipe, 200) took %.0f ms", took);

    if (write(pipefd[1], "x", 1) != 1) CHECK(0, "write pipe: %s", strerror(errno));
    q.revents = 0;
    r = poll(&q, 1, 3000);
    CHECK(r == 1 && q.revents == POLLIN, "poll(full pipe) = %d revents %#x", r, q.revents);
    close(pipefd[0]);
    close(pipefd[1]);
}

// A regular file opened inside the program: the same rules as inherited stdio.
static void own_regular_file(void) {
    char path[] = "/tmp/stdio-poll-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { CHECK(0, "mkstemp: %s", strerror(errno)); return; }
    unlink(path);
    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    int r = poll(&p, 1, 3000);
    CHECK(r == 1 && p.revents == (POLLIN | POLLOUT), "poll(own file) = %d revents %#x", r, p.revents);
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN};
    r = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    CHECK(r == -1 && errno == EPERM, "epoll_ctl(ADD own file) = %d errno %d", r, r < 0 ? errno : 0);
    close(ep);
    close(fd);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "default";
    // Close-on-exec probes from the Rust runtime also use fcntl.
    for (int fd = 0; fd < 3; fd++)
        CHECK(fcntl(fd, F_GETFD) >= 0, "fcntl(%d, F_GETFD): %s", fd, strerror(errno));
    std_fds_no_events();
    std_fds_ready();
    mixed_with_pipe();
    own_regular_file();
    printf("stdio %s/%s/%s\n", kind(0), kind(1), kind(2));
    if (failures) {
        printf("stdio-poll-failed %s failures=%d\n", mode, failures);
        return 1;
    }
    printf("stdio-poll-ok %s\n", mode);
    return 0;
}
