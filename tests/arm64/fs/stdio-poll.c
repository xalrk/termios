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
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/signalfd.h>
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

// ---- readiness matrix -------------------------------------------------
// Every descriptor kind through poll, ppoll, select, pselect and epoll, with
// no events, several events, the same descriptor listed several times, a
// negative descriptor and a closed one. Results are printed, not judged: the
// script compares them with the native run line by line. A few rules are
// checked here too because they are what broke real programs: poll must not
// fail for an entry with no events or a repeated descriptor.

static void show_poll(const char *kind, const char *test, struct pollfd *p, int n, int r) {
    printf("%-12s %-10s ret=%d", kind, test, r < 0 ? -errno : r);
    for (int i = 0; i < n; i++)
        printf(" %#x", p[i].revents);
    printf("\n");
}

static void matrix_kind(const char *kind, int fd, bool with_epoll) {
    struct pollfd p[4];
    int r;

    p[0] = (struct pollfd) {fd, 0, 0};
    r = poll(p, 1, 0);
    show_poll(kind, "none", p, 1, r);
    CHECK(r >= 0, "%s: poll with no events failed: %s", kind, strerror(errno));

    p[0] = (struct pollfd) {fd, POLLIN | POLLOUT, 0};
    r = poll(p, 1, 0);
    show_poll(kind, "in|out", p, 1, r);
    int ready = r > 0;

    p[0] = (struct pollfd) {fd, POLLIN, 0};
    p[1] = (struct pollfd) {fd, 0, 0};
    p[2] = (struct pollfd) {fd, POLLOUT, 0};
    p[3] = (struct pollfd) {-1, POLLIN, 0};
    r = poll(p, 4, 0);
    show_poll(kind, "repeated", p, 4, r);
    CHECK(r >= 0, "%s: poll with a repeated fd failed: %s", kind, strerror(errno));

    struct timespec zero = {0, 0};
    p[0] = (struct pollfd) {fd, POLLIN | POLLOUT, 0};
    r = ppoll(p, 1, &zero, NULL);
    show_poll(kind, "ppoll", p, 1, r);

    if (ready) {  // an infinite timeout must return at once for a ready fd
        p[0] = (struct pollfd) {fd, POLLIN | POLLOUT, 0};
        r = ppoll(p, 1, NULL, NULL);
        show_poll(kind, "ppoll-inf", p, 1, r);
    } else {      // a finite one must wait for about its length
        p[0] = (struct pollfd) {fd, POLLIN, 0};
        double start = now_ms();
        r = poll(p, 1, 150);
        double took = now_ms() - start;
        printf("%-12s %-10s ret=%d waited=%s\n", kind, "poll-150", r < 0 ? -errno : r,
               took >= 100 ? "yes" : "no");
    }

    fd_set rd, wr;
    FD_ZERO(&rd); FD_ZERO(&wr);
    if (fd >= 0) { FD_SET(fd, &rd); FD_SET(fd, &wr); }
    struct timeval tv = {0, 0};
    r = select(fd + 1, &rd, &wr, NULL, &tv);
    printf("%-12s %-10s ret=%d r=%d w=%d\n", kind, "select", r < 0 ? -errno : r,
           r > 0 && FD_ISSET(fd, &rd), r > 0 && FD_ISSET(fd, &wr));

    FD_ZERO(&rd); FD_ZERO(&wr);
    FD_SET(fd, &rd);
    sigset_t mask;  // the current mask: a signalfd row keeps its signal pending
    sigprocmask(SIG_SETMASK, NULL, &mask);
    r = pselect(fd + 1, &rd, NULL, NULL, &zero, &mask);
    printf("%-12s %-10s ret=%d r=%d\n", kind, "pselect-r", r < 0 ? -errno : r, r > 0 && FD_ISSET(fd, &rd));

    for (int with_events = 0; with_epoll && with_events < 2; with_events++) {
        int ep = epoll_create1(0);
        struct epoll_event ev = {.events = with_events ? EPOLLIN | EPOLLOUT : 0, .data.u32 = 7};
        r = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
        int add = r < 0 ? -errno : r;
        struct epoll_event out[2] = {{0}};
        int n = add == 0 ? epoll_wait(ep, out, 2, 0) : 0;
        printf("%-12s %-10s add=%d n=%d events=%#x\n", kind, with_events ? "epoll-io" : "epoll-0",
               add, n < 0 ? -errno : n, n > 0 ? out[0].events : 0);
        close(ep);
    }
}

static void matrix_one(const char *kind, int fd) {
    matrix_kind(kind, fd, true);
}

static void matrix(void) {
    int pr[2], ph[2], sp[2], sd[2];
    if (pipe(pr) < 0 || pipe(ph) < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sp) < 0 ||
            socketpair(AF_UNIX, SOCK_STREAM, 0, sd) < 0) {
        CHECK(0, "setup: %s", strerror(errno));
        return;
    }
    if (write(ph[1], "x", 1) != 1 || write(sd[1], "x", 1) != 1)
        CHECK(0, "setup write: %s", strerror(errno));
    int phup[2];
    if (pipe(phup) == 0)
        close(phup[1]);
    int efd0 = eventfd(0, 0), efd1 = eventfd(1, 0);
    char path[] = "/tmp/stdio-poll-matrix-XXXXXX";
    int file = mkstemp(path);
    unlink(path);
    int devnull = open("/dev/null", O_RDWR);
    int dir = open("/", O_RDONLY | O_DIRECTORY);
    int master = posix_openpt(O_RDWR | O_NOCTTY), slave = -1;
    if (master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0)
        slave = open(ptsname(master), O_RDWR | O_NOCTTY);

    matrix_one("pipe-empty", pr[0]);
    matrix_one("pipe-write", pr[1]);
    matrix_one("pipe-data", ph[0]);
    matrix_one("pipe-hup", phup[0]);
    matrix_one("sock-empty", sp[0]);
    matrix_one("sock-data", sd[0]);
    matrix_one("eventfd-0", efd0);
    matrix_one("eventfd-1", efd1);
    matrix_one("file", file);
    matrix_one("dev-null", devnull);
    matrix_one("directory", dir);
    matrix_one("pty-master", master);
    matrix_one("pty-slave", slave);
    // Files without a poll operation inside the guest kernel: procfs and
    // tmpfs. /proc/ish/version exists only in the emulator; natively the same
    // kind of file (a procfs regular file) stands in for it.
    int up = open("/proc/uptime", O_RDONLY);
    // The emulator has no /proc/self/status yet; /proc/meminfo is the same
    // kind of file there.
    int status = open("/proc/self/status", O_RDONLY);
    if (status < 0)
        status = open("/proc/meminfo", O_RDONLY);
    int ish = open("/proc/ish/version", O_RDONLY);
    if (ish < 0)
        ish = open("/proc/self/stat", O_RDONLY);
    // Whether epoll accepts /proc/uptime depends on the kernel version (newer
    // kernels give every proc_create file a default poll), so leave it out.
    matrix_kind("proc-uptime", up, false);
    matrix_one("proc-status", status);
    matrix_one("proc-node", ish);
    // tmpfs: mount one where allowed (the guest runs as root), otherwise use
    // the host's /dev/shm, which is tmpfs on Linux.
    char tdir[] = "/tmp/stdio-poll-tmpfs";
    mkdir(tdir, 0700);
    bool mounted = mount("tmpfs", tdir, "tmpfs", 0, NULL) == 0;
    char tpath[64];
    snprintf(tpath, sizeof(tpath), "%s/stdio-poll-f", mounted ? tdir : "/dev/shm");
    int tmp = open(tpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
    unlink(tpath);
    matrix_one("tmpfs-file", tmp);
    close(tmp);
    // No umount: the emulator aborts on a tmpfs umount ("TODO: tmpfs
    // umount"), and its mounts end with the emulator process anyway.
    if (!mounted)
        rmdir(tdir);
    matrix_one("stdin", 0);
    matrix_one("stdout", 1);

    // Descriptors with their own readiness. A signalfd with nothing pending
    // and an empty epoll descriptor are never ready, natively and in the
    // emulator. The emulator does not model the rest yet and reports them
    // never ready (run-stdio-poll.sh lists them as expected differences): a
    // signalfd with a signal pending, a message queue (Linux reports an
    // empty queue writable) and an epoll descriptor with a ready member.
    sigset_t usr;
    sigemptyset(&usr);
    sigaddset(&usr, SIGUSR1);
    sigaddset(&usr, SIGUSR2);
    sigprocmask(SIG_BLOCK, &usr, NULL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, SIGUSR1);
    int sfd_empty = signalfd(-1, &one, 0);
    sigemptyset(&one);
    sigaddset(&one, SIGUSR2);
    int sfd_pending = signalfd(-1, &one, 0);
    raise(SIGUSR2);
    matrix_one("signalfd-0", sfd_empty);
    matrix_one("signalfd-1", sfd_pending);
    close(sfd_empty);
    close(sfd_pending);
    struct mq_attr attr = {.mq_maxmsg = 4, .mq_msgsize = 16};
    mq_unlink("/stdio-poll-mq");
    mqd_t mq = mq_open("/stdio-poll-mq", O_RDWR | O_CREAT | O_EXCL, 0600, &attr);
    if (mq == (mqd_t) -1)
        CHECK(0, "mq_open: %s", strerror(errno));
    mq_unlink("/stdio-poll-mq");
    if (mq != (mqd_t) -1) {
        matrix_one("mqueue", mq);
        mq_close(mq);
    }
    int ep_empty = epoll_create1(0), ep_ready = epoll_create1(0);
    struct epoll_event member = {.events = EPOLLIN};
    if (epoll_ctl(ep_ready, EPOLL_CTL_ADD, ph[0], &member) < 0)
        CHECK(0, "epoll_ctl(pipe with data): %s", strerror(errno));
    matrix_one("epoll-0", ep_empty);
    matrix_one("epoll-1", ep_ready);
    close(ep_empty);
    close(ep_ready);

    // A closed descriptor: poll reports POLLNVAL in revents and succeeds,
    // select and epoll fail with EBADF. The epoll fd is made first so that it
    // cannot take the closed number.
    int ep = epoll_create1(0);
    int closed = dup(0);
    close(closed);
    struct pollfd p[2] = {{closed, POLLIN, 0}, {pr[1], POLLOUT, 0}};
    int r = poll(p, 2, 0);
    show_poll("closed", "poll", p, 2, r);
    CHECK(r == 2 && p[0].revents == POLLNVAL, "closed fd: poll = %d revents %#x", r, p[0].revents);
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(closed, &rd);
    struct timeval tv = {0, 0};
    r = select(closed + 1, &rd, NULL, NULL, &tv);
    printf("%-12s %-10s ret=%d\n", "closed", "select", r < 0 ? -errno : r);
    struct epoll_event ev = {.events = EPOLLIN};
    r = epoll_ctl(ep, EPOLL_CTL_ADD, closed, &ev);
    printf("%-12s %-10s add=%d\n", "closed", "epoll", r < 0 ? -errno : r);
    close(ep);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "default";
    if (strcmp(mode, "matrix") == 0) {
        matrix();
        if (failures) {
            printf("stdio-poll-failed %s failures=%d\n", mode, failures);
            return 1;
        }
        printf("stdio-poll-ok %s\n", mode);
        return 0;
    }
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
