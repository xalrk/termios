// Passing descriptors over Unix sockets (SCM_RIGHTS), as Wayland compositors
// and X servers do: one and several descriptors over stream and datagram
// sockets, to a child and to the same process, peeked (MSG_PEEK), into a
// control buffer too small for them (MSG_CTRUNC) or none at all, with the
// sender closed before the receipt, a socket passed while it has descriptors
// of its own in flight, a socket passed over itself, and a memfd. Each case
// runs in its own process and checks that the descriptors received work and
// that no descriptor is left open after it. Run natively and in the guest.
//
//   scm-rights DIR [CASE]      DIR is a writable directory for socket names
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *dir;
static int failures;

#define FAIL(...) do { \
        printf("  FAIL %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); failures++; } while (0)
#define CHECK(cond) do { if (!(cond)) FAIL("%s (errno %d %s)", #cond, errno, strerror(errno)); } while (0)

static int open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n - 1; // the directory's own descriptor
}

// Sends data with n descriptors in one SCM_RIGHTS message (or split into two
// control messages when split is set). Returns sendmsg's result.
static ssize_t send_fds(int sock, const char *data, const int *fds, int n, bool split, int flags) {
    char control[CMSG_SPACE(sizeof(int) * 256) * 2];
    memset(control, 0, sizeof(control));
    struct iovec iov = {(void *) data, strlen(data)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    if (n > 0) {
        msg.msg_control = control;
        int first = split ? n / 2 : n;
        struct cmsghdr *c = (struct cmsghdr *) control;
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * first);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * first);
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * first);
        if (split) {
            c = (struct cmsghdr *) (control + CMSG_SPACE(sizeof(int) * first));
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * (n - first));
            memcpy(CMSG_DATA(c), fds + first, sizeof(int) * (n - first));
            msg.msg_controllen += CMSG_SPACE(sizeof(int) * (n - first));
        }
    }
    return sendmsg(sock, &msg, flags);
}

// Receives into buf with room for `room` descriptors (-1: no control
// buffer). The descriptors go to fds, their count to *n, msg_flags to *mflags.
static ssize_t recv_fds(int sock, char *buf, size_t size, int *fds, int room, int *n, int *mflags, int flags) {
    char control[CMSG_SPACE(sizeof(int) * 256)];
    struct iovec iov = {buf, size};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    if (room >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = room == 0 ? 0 : CMSG_SPACE(sizeof(int) * room);
        if (room == 0)
            msg.msg_control = NULL;
    }
    *n = 0;
    ssize_t r = recvmsg(sock, &msg, flags);
    if (r < 0)
        return r;
    buf[r < (ssize_t) size ? r : (ssize_t) size - 1] = '\0';
    if (mflags)
        *mflags = msg.msg_flags;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        int count = (int) ((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(fds + *n, CMSG_DATA(c), sizeof(int) * count);
        *n += count;
    }
    return r;
}

// A pipe whose write end is passed: writing through the received copy must
// reach the read end.
static bool pipe_works(int read_end, int write_copy, const char *word) {
    if (write(write_copy, word, strlen(word)) != (ssize_t) strlen(word))
        return false;
    char buf[64] = {0};
    ssize_t r = read(read_end, buf, sizeof(buf) - 1);
    return r == (ssize_t) strlen(word) && strcmp(buf, word) == 0;
}

static void one_and_many(int type) {
    int sv[2], p[3][2];
    CHECK(socketpair(AF_UNIX, type, 0, sv) == 0);
    for (int i = 0; i < 3; i++)
        CHECK(pipe(p[i]) == 0);
    int send1[1] = {p[0][1]};
    CHECK(send_fds(sv[0], "one", send1, 1, false, 0) == 3);
    int send3[3] = {p[0][1], p[1][1], p[2][1]};
    CHECK(send_fds(sv[0], "three", send3, 3, false, 0) == 5);
    CHECK(send_fds(sv[0], "split", send3, 3, true, 0) == 5);
    char buf[64];
    int got[256], n = 0, mflags = 0;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 8, &n, &mflags, 0) == 3 && n == 1 && !strcmp(buf, "one"));
    if (n == 1) {
        CHECK(pipe_works(p[0][0], got[0], "a"));
        close(got[0]);
    }
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 8, &n, &mflags, 0) == 5 && n == 3 && !strcmp(buf, "three"));
    for (int i = 0; i < n && n == 3; i++) {
        CHECK(pipe_works(p[i][0], got[i], "b"));
        close(got[i]);
    }
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 8, &n, &mflags, 0) == 5 && n == 3 && !strcmp(buf, "split"));
    for (int i = 0; i < n && n == 3; i++) {
        CHECK(pipe_works(p[i][0], got[i], "c"));
        close(got[i]);
    }
    for (int i = 0; i < 3; i++) {
        close(p[i][0]);
        close(p[i][1]);
    }
    close(sv[0]);
    close(sv[1]);
}
static void case_stream(void) { one_and_many(SOCK_STREAM); }
static void case_dgram(void) { one_and_many(SOCK_DGRAM); }
static void case_seqpacket(void) { one_and_many(SOCK_SEQPACKET); }

static void make_name(struct sockaddr_un *addr, const char *name) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/%s", dir, name);
    unlink(addr->sun_path);
}

// connect/accept, descriptors in both directions.
static void case_accepted(void) {
    struct sockaddr_un addr;
    make_name(&addr, "scm-listen");
    int l = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(l, (struct sockaddr *) &addr, sizeof(addr)) == 0 && listen(l, 4) == 0);
    CHECK(connect(c, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    int s = accept(l, NULL, NULL);
    CHECK(s >= 0);
    int p[2];
    CHECK(pipe(p) == 0);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(send_fds(c, "up", &p[1], 1, false, 0) == 2);
    CHECK(recv_fds(s, buf, sizeof(buf), got, 4, &n, &mflags, 0) == 2 && n == 1);
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "u")); close(got[0]); }
    CHECK(send_fds(s, "down", &p[1], 1, false, 0) == 4);
    CHECK(recv_fds(c, buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1);
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "d")); close(got[0]); }
    close(p[0]); close(p[1]); close(s); close(c); close(l);
    unlink(addr.sun_path);
}

// An unconnected datagram socket sending to a bound one by name.
static void case_dgram_named(void) {
    struct sockaddr_un addr;
    make_name(&addr, "scm-dgram");
    int r = socket(AF_UNIX, SOCK_DGRAM, 0), s = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(r, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    int p[2];
    CHECK(pipe(p) == 0);
    char control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = {"named", 5};
    struct msghdr msg = {.msg_name = &addr, .msg_namelen = sizeof(addr), .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &p[1], sizeof(int));
    CHECK(sendmsg(s, &msg, 0) == 5);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(r, buf, sizeof(buf), got, 4, &n, &mflags, 0) == 5 && n == 1);
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "n")); close(got[0]); }
    // connect() then send: the same.
    CHECK(connect(s, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    CHECK(send_fds(s, "conn", &p[1], 1, false, 0) == 4);
    CHECK(recv_fds(r, buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1);
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "m")); close(got[0]); }
    close(p[0]); close(p[1]); close(r); close(s);
    unlink(addr.sun_path);
}

// A child sends and exits (closing everything it had) before the parent
// receives.
static void case_child(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int q[2];
        if (pipe(q) < 0) _exit(2);
        int fds[2] = {p[1], q[0]};
        if (send_fds(sv[1], "kid", fds, 2, false, 0) != 3) _exit(3);
        if (write(q[1], "from-child", 10) != 10) _exit(4);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(sv[1]);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(sv[0], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 3 && n == 2);
    if (n == 2) {
        CHECK(pipe_works(p[0], got[0], "k"));
        char data[16] = {0};
        CHECK(read(got[1], data, sizeof(data)) == 10 && !memcmp(data, "from-child", 10));
        close(got[0]);
        close(got[1]);
    }
    close(p[0]); close(p[1]); close(sv[0]);
}

// MSG_PEEK installs copies and leaves the message; the real receipt gets the
// descriptors again.
static void case_peek(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    CHECK(send_fds(sv[0], "peek", &p[1], 1, false, 0) == 4);
    CHECK(send_fds(sv[0], "next", &p[1], 1, false, 0) == 4);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, MSG_PEEK) == 4 && !strcmp(buf, "peek"));
    printf("  peek: %d descriptor(s)\n", n);
    for (int i = 0; i < n; i++) {
        CHECK(pipe_works(p[0], got[i], "p"));
        close(got[i]);
    }
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1 && !strcmp(buf, "peek"));
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "q")); close(got[0]); }
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1 && !strcmp(buf, "next"));
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "r")); close(got[0]); }
    close(p[0]); close(p[1]); close(sv[0]); close(sv[1]);
}

// Room for one descriptor of three: MSG_CTRUNC, the first is installed, the
// others are closed; no control buffer at all: none. The next message still
// brings its own descriptors.
static void case_ctrunc(void) {
    int sv[2], p[3][2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    for (int i = 0; i < 3; i++)
        CHECK(pipe(p[i]) == 0);
    int three[3] = {p[0][1], p[1][1], p[2][1]};
    CHECK(send_fds(sv[0], "trunc", three, 3, false, 0) == 5);
    CHECK(send_fds(sv[0], "none", three, 3, false, 0) == 4);
    CHECK(send_fds(sv[0], "after", &p[2][1], 1, false, 0) == 5);
    char buf[64];
    int got[8], n = 0, mflags = 0;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 1, &n, &mflags, 0) == 5 && !strcmp(buf, "trunc"));
    printf("  short control buffer: %d descriptor(s), flags %#x\n", n, mflags);
    CHECK(mflags & MSG_CTRUNC);
    CHECK(n < 3); // as many as fit in CMSG_SPACE(sizeof(int)), in order
    for (int i = 0; i < n && n < 3; i++) {
        CHECK(pipe_works(p[i][0], got[i], "t"));
        close(got[i]);
    }
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 0, &n, &mflags, 0) == 4 && n == 0 && !strcmp(buf, "none"));
    CHECK(mflags & MSG_CTRUNC);
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 5 && n == 1 && !strcmp(buf, "after"));
    if (n == 1) { CHECK(pipe_works(p[2][0], got[0], "x")); close(got[0]); }
    for (int i = 0; i < 3; i++) {
        close(p[i][0]);
        close(p[i][1]);
    }
    close(sv[0]); close(sv[1]);
}

// The sender closes the passed descriptor and its socket before the
// receiver looks.
static void case_sender_closed(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    int w = dup(p[1]);
    CHECK(send_fds(sv[0], "gone", &w, 1, false, 0) == 4);
    close(w);
    close(sv[0]);
    close(p[1]);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1);
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "g")); close(got[0]); }
    // The last write end is gone: end of file.
    char c;
    CHECK(read(p[0], &c, 1) == 0);
    close(p[0]); close(sv[1]);
}

// A socket with a descriptor of its own in flight is passed, then the
// receiver takes the descriptor out of it.
static void case_in_flight_socket(void) {
    int a[2], b[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    CHECK(pipe(p) == 0);
    CHECK(send_fds(b[0], "inner", &p[1], 1, false, 0) == 5); // in flight on b[1]
    CHECK(send_fds(a[0], "outer", &b[1], 1, false, 0) == 5); // b[1] in flight on a[1]
    close(b[1]);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(a[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 5 && n == 1);
    if (n == 1) {
        int inner[8], m = 0;
        CHECK(recv_fds(got[0], buf, sizeof(buf), inner, 4, &m, &mflags, 0) == 5 && m == 1 && !strcmp(buf, "inner"));
        if (m == 1) { CHECK(pipe_works(p[0], inner[0], "i")); close(inner[0]); }
        close(got[0]);
    }
    close(b[0]);
    // Again, but the receiver closes without taking anything: the socket in
    // flight is closed with its own descriptor in flight.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    CHECK(send_fds(b[0], "inner", &p[1], 1, false, 0) == 5);
    CHECK(send_fds(a[0], "outer", &b[1], 1, false, 0) == 5);
    close(b[1]);
    close(b[0]);
    close(a[1]);
    close(a[0]);
    close(p[1]);
    char c;
    CHECK(read(p[0], &c, 1) == 0); // every copy of the write end is closed
    close(p[0]);
}

// A socket passed over itself (to its own receive queue), received, and once
// more left there when everything is closed.
static void case_self(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(send_fds(sv[0], "self", &sv[1], 1, false, 0) == 4);
    char buf[64];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 1);
    if (n == 1) {
        CHECK(send_fds(sv[0], "x", NULL, 0, false, 0) == 1);
        CHECK(read(got[0], buf, 1) == 1 && buf[0] == 'x');
        close(got[0]);
    }
    CHECK(send_fds(sv[0], "loop", &sv[1], 1, false, 0) == 4);
    close(sv[0]);
    close(sv[1]);
}

// A memfd passed to a child, which reads it.
static void case_memfd(void) {
    int m = (int) syscall(SYS_memfd_create, "scm-test", 0);
    if (m < 0) {
        printf("  memfd_create: %s\n", strerror(errno));
        FAIL("memfd_create");
        return;
    }
    CHECK(write(m, "memfd-data", 10) == 10);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        char buf[64];
        int got[8], n = 0, mflags;
        if (recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) != 3 || n != 1) _exit(2);
        char data[16] = {0};
        if (pread(got[0], data, 10, 0) != 10 || memcmp(data, "memfd-data", 10)) _exit(3);
        _exit(0);
    }
    close(sv[1]);
    CHECK(send_fds(sv[0], "mfd", &m, 1, false, 0) == 3);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        FAIL("child reading the memfd: status %#x", status);
    close(sv[0]);
    close(m);
}

// The most descriptors one message may carry (253), and one more.
static void case_limit(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    int fds[254];
    for (int i = 0; i < 254; i++)
        fds[i] = p[1];
    CHECK(send_fds(sv[0], "max", fds, 253, false, 0) == 3);
    errno = 0;
    CHECK(send_fds(sv[0], "over", fds, 254, false, 0) == -1 && errno == EINVAL);
    char buf[64];
    int got[256], n = 0, mflags;
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 253, &n, &mflags, 0) == 3 && n == 253);
    for (int i = 0; i < n; i++)
        close(got[i]);
    close(p[0]); close(p[1]); close(sv[0]); close(sv[1]);
}

// A non-blocking send refused for a full buffer keeps nothing queued.
static void case_full(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    CHECK(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
    int sent = 0;
    while (send_fds(sv[0], "fill", NULL, 0, false, 0) == 4)
        sent++;
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    CHECK(send_fds(sv[0], "late", &p[1], 1, false, 0) == -1);
    char buf[64];
    int got[8], n = 0, mflags;
    for (int i = 0; i < sent; i++)
        CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 4 && n == 0);
    CHECK(send_fds(sv[0], "ok", &p[1], 1, false, 0) == 2);
    CHECK(recv_fds(sv[1], buf, sizeof(buf), got, 4, &n, &mflags, 0) == 2 && n == 1 && !strcmp(buf, "ok"));
    if (n == 1) { CHECK(pipe_works(p[0], got[0], "f")); close(got[0]); }
    close(p[0]); close(p[1]); close(sv[0]); close(sv[1]);
}

// Sockets passed over themselves and closed unreceived, many times: each
// circle must be collected (on the emulator, a bounded number of messages
// may be in flight, so an uncollected circle would refuse later sends).
static void case_cycles(void) {
    for (int i = 0; i < 1000; i++) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
            FAIL("socketpair %d: %s", i, strerror(errno));
            return;
        }
        if (send_fds(sv[0], "c", sv, 2, false, 0) != 1) {
            FAIL("send %d: %s", i, strerror(errno));
            close(sv[0]);
            close(sv[1]);
            return;
        }
        close(sv[0]);
        close(sv[1]);
    }
}

// The emulator bounds the messages with descriptors one socket has in
// flight (128): the next send is refused with ETOOMANYREFS until the
// receiver takes some.
static void case_in_flight_limit(void) {
    if (getenv("SCM_RIGHTS_GUEST") == NULL) {
        printf("  (emulator only)\n");
        return;
    }
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(pipe(p) == 0);
    int sent = 0;
    while (sent < 200 && send_fds(sv[0], "m", &p[1], 1, false, 0) == 1)
        sent++;
    printf("  %d sent before %s\n", sent, strerror(errno));
    CHECK(sent == 128 && errno == ETOOMANYREFS);
    char buf[8];
    int got[8], n = 0, mflags;
    CHECK(recv_fds(sv[1], buf, 1, got, 4, &n, &mflags, 0) == 1 && n == 1);
    if (n == 1)
        close(got[0]);
    CHECK(send_fds(sv[0], "m", &p[1], 1, false, 0) == 1);
    close(sv[0]);
    close(sv[1]);
    close(p[0]);
    close(p[1]);
}

// A send with a descriptor racing the close of the receiving end, while
// another thread passes sockets over themselves and closes them (which runs
// the emulator's collector): nothing may be left pointing at a closed
// socket. Run many times; a use after free shows up as a crash, a hang or a
// leak.
static int race_pipe[2];
static volatile int churn_stop;
static void *race_send(void *arg) {
    int *sv = arg;
    send_fds(sv[0], "r", &race_pipe[1], 1, false, MSG_DONTWAIT);
    return NULL;
}
static void *race_close(void *arg) {
    int *sv = arg;
    close(sv[1]);
    return NULL;
}
static void *race_churn(void *arg) {
    (void) arg;
    while (!churn_stop) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
            continue;
        send_fds(sv[0], "c", sv, 2, false, MSG_DONTWAIT);
        close(sv[0]);
        close(sv[1]);
    }
    return NULL;
}
static void case_close_race(void) {
    CHECK(pipe(race_pipe) == 0);
    pthread_t churn;
    CHECK(pthread_create(&churn, NULL, race_churn, NULL) == 0);
    for (int i = 0; i < 3000; i++) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
            FAIL("socketpair %d: %s", i, strerror(errno));
            break;
        }
        pthread_t a, b;
        CHECK(pthread_create(&a, NULL, race_send, sv) == 0);
        CHECK(pthread_create(&b, NULL, race_close, sv) == 0);
        pthread_join(a, NULL);
        pthread_join(b, NULL);
        close(sv[0]);
    }
    churn_stop = 1;
    pthread_join(churn, NULL);
    close(race_pipe[0]);
    close(race_pipe[1]);
}

static const struct { const char *name; void (*run)(void); } cases[] = {
    {"stream", case_stream}, {"dgram", case_dgram}, {"seqpacket", case_seqpacket},
    {"accepted", case_accepted}, {"dgram-named", case_dgram_named}, {"child", case_child},
    {"peek", case_peek}, {"ctrunc", case_ctrunc}, {"sender-closed", case_sender_closed},
    {"in-flight-socket", case_in_flight_socket}, {"self", case_self}, {"memfd", case_memfd},
    {"limit", case_limit}, {"full", case_full}, {"cycles", case_cycles},
    {"in-flight-limit", case_in_flight_limit}, {"close-race", case_close_race},
};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: scm-rights DIR [CASE]\n");
        return 2;
    }
    dir = argv[1];
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc > 2 && strcmp(argv[2], cases[i].name) != 0)
            continue;
        pid_t pid = fork();
        if (pid == 0) {
            alarm(60); // a case that hangs fails instead of holding the run
            int before = open_fds();
            cases[i].run();
            int after = open_fds();
            if (after != before)
                FAIL("%d descriptor(s) open before, %d after", before, after);
            _exit(failures ? 1 : 0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        printf("scm-rights %s: %s", cases[i].name, ok ? "ok" : "FAILED");
        if (!ok)
            printf(" (status %#x)", status);
        printf("\n");
        failed += !ok;
    }
    if (failed == 0)
        printf("scm-rights-ok\n");
    return failed ? 1 : 0;
}
