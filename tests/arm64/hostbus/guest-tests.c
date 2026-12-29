// Guest-side host bus tests, run under the emulator against the test build's
// fake providers. Each subcommand prints "PASS name" lines or "FAIL ..." and
// exits nonzero on failure.
//   hostbus-guest-tests all | ordering | cancel | slow | concurrent | fork |
//                       cloexec | death | poll | eintr | perf
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "termios_bus.h"

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        fflush(stdout); \
        failures++; \
        return; \
    } \
} while (0)

static void pass(const char *name) {
    printf("PASS %s\n", name);
    fflush(stdout);
}

static void conn_open(struct tb_conn *c) {
    if (tb_open(c) < 0) {
        printf("FAIL cannot open %s: %s\n", TB_DEVICE, strerror(errno));
        exit(1);
    }
}

static int stat_value(struct tb_conn *c, const char *svc, const char *key) {
    struct tb_frame r;
    if (tb_call(c, svc, "stats", NULL, 0, 0, 5000, &r) < 0)
        return -1;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr((char *) r.payload, pat);
    int v = p ? atoi(p + strlen(pat)) : -1;
    tb_frame_free(&r);
    return v;
}

// Receives frames until the END frame of chan; skips CREDIT and others.
static int recv_end(struct tb_conn *c, uint32_t chan, struct tb_frame *out, int ms) {
    int64_t deadline = tb_now_ms() + ms;
    for (;;) {
        int err = tb_recv(c, out, deadline);
        if (err < 0)
            return err;
        if (out->hdr.chan == chan && (out->hdr.flags & TB_F_END))
            return 0;
        tb_frame_free(out);
    }
}

static void t_ordering(void) {
    struct tb_conn c;
    conn_open(&c);
    // 60 pipelined calls (within the 64 reply slots), answered by channel.
    char params[64];
    for (int i = 0; i < 60; i++) {
        snprintf(params, sizeof(params), "{\"i\":%d}", i);
        CHECK(tb_open_chan(&c, "test.echo", "ping", params, strlen(params), TB_F_CALL, 0) == i + 1, "open %d", i);
    }
    int seen = 0;
    while (seen < 60) {
        struct tb_frame f;
        CHECK(tb_recv(&c, &f, tb_now_ms() + 5000) == 0, "recv");
        if (f.hdr.type == TB_REPLY) {
            snprintf(params, sizeof(params), "{\"i\":%u}", f.hdr.chan - 1);
            CHECK(strcmp((char *) f.payload, params) == 0, "reply %s for chan %u", f.payload, f.hdr.chan);
            seen++;
        }
        tb_frame_free(&f);
    }
    // A slow call does not delay a later fast one.
    uint32_t slow = (uint32_t) tb_open_chan(&c, "test.echo", "sleep", "{\"ms\":200}", 10, TB_F_CALL, 0);
    uint32_t fast = (uint32_t) tb_open_chan(&c, "test.echo", "ping", "{}", 2, TB_F_CALL, 0);
    struct tb_frame f;
    CHECK(tb_recv(&c, &f, tb_now_ms() + 5000) == 0 && f.hdr.chan == fast, "fast reply first (got %u)", f.hdr.chan);
    tb_frame_free(&f);
    CHECK(recv_end(&c, slow, &f, 5000) == 0 && f.hdr.type == TB_REPLY, "slow reply");
    tb_frame_free(&f);
    // Stream data arrives in order.
    uint32_t s = (uint32_t) tb_open_chan(&c, "test.echo", "stream", NULL, 0, 0, 0);
    char msg[32];
    for (int i = 0; i < 100; i++) {
        snprintf(msg, sizeof(msg), "%04d", i);
        CHECK(tb_send(&c, TB_DATA, 0, s, 0, msg, 4) == 0, "data");
    }
    tb_send(&c, TB_DATA, TB_F_EOF, s, 0, NULL, 0);
    char got[401] = {0};
    size_t n = 0;
    bool eof = false;
    while (!eof) {
        CHECK(tb_recv(&c, &f, tb_now_ms() + 5000) == 0, "stream recv");
        if (f.hdr.chan == s && f.hdr.type == TB_DATA) {
            CHECK(n + f.hdr.len <= 400, "too much data");
            memcpy(got + n, f.payload, f.hdr.len);
            n += f.hdr.len;
            eof = f.hdr.flags & TB_F_EOF;
        }
        tb_frame_free(&f);
    }
    for (int i = 0; i < 100; i++) {
        snprintf(msg, sizeof(msg), "%04d", i);
        CHECK(memcmp(got + 4 * i, msg, 4) == 0, "order at %d", i);
    }
    tb_close(&c);
    pass("ordering");
}

static void t_cancel(void) {
    struct tb_conn c;
    conn_open(&c);
    int before = stat_value(&c, "test.echo", "canceled");
    uint32_t ch = (uint32_t) tb_open_chan(&c, "test.echo", "hang", "{}", 2, TB_F_CALL, 0);
    usleep(50000);
    int64_t t0 = tb_now_ms();
    CHECK(tb_send(&c, TB_CANCEL, 0, ch, 0, NULL, 0) == 0, "cancel");
    struct tb_frame f;
    CHECK(recv_end(&c, ch, &f, 5000) == 0 && f.hdr.type == TB_ERROR && tb_error_errno(&f) == ECANCELED, "canceled");
    int64_t took = tb_now_ms() - t0;
    tb_frame_free(&f);
    int after = -1;
    for (int i = 0; i < 100 && after <= before; i++) {
        after = stat_value(&c, "test.echo", "canceled");
        usleep(10000);
    }
    CHECK(after == before + 1, "provider canceled %d -> %d", before, after);
    // Timeout set by the guest.
    struct tb_frame r;
    t0 = tb_now_ms();
    int err = tb_call(&c, "test.echo", "hang", "{}", 2, 0, 300, &r);
    CHECK(err == -ETIMEDOUT, "timeout err %d", err);
    int64_t tt = tb_now_ms() - t0;
    tb_frame_free(&r);
    CHECK(tt >= 290 && tt < 3000, "timeout after %lld ms", (long long) tt);
    // CLOSE on a stream is answered with the END frame.
    uint32_t s = (uint32_t) tb_open_chan(&c, "test.echo", "stream", NULL, 0, 0, 0);
    CHECK(tb_send(&c, TB_CLOSE, 0, s, 0, NULL, 0) == 0, "close");
    CHECK(recv_end(&c, s, &f, 5000) == 0 && f.hdr.type == TB_CLOSE, "close answered");
    tb_frame_free(&f);
    tb_close(&c);
    printf("INFO cancel-latency-ms %lld\n", (long long) took);
    pass("cancel");
}

static void t_slow(void) {
    struct tb_conn c;
    conn_open(&c);
    uint32_t ch = (uint32_t) tb_open_chan(&c, "test.echo", "flood", "{\"count\":3000,\"size\":100}", 25, 0, 0);
    usleep(500000); // slow reader: the provider must be throttled
    unsigned seq = 0, credit = 0, eagain = 0;
    for (;;) {
        struct tb_frame f;
        CHECK(tb_recv(&c, &f, tb_now_ms() + 20000) == 0, "recv at %u", seq);
        if (f.hdr.chan == ch && f.hdr.type == TB_EVENT) {
            const char *p = strstr((char *) f.payload, "\"seq\":");
            CHECK(p && (unsigned) atoi(p + 6) == seq, "order %s at %u", f.payload, seq);
            const char *e = strstr((char *) f.payload, "\"eagain\":");
            if (e)
                eagain = (unsigned) atoi(e + 9);
            seq++;
            credit += f.hdr.len;
            if (credit > 8192) {
                tb_send(&c, TB_CREDIT, 0, ch, credit, NULL, 0);
                credit = 0;
            }
        }
        bool end = f.hdr.chan == ch && (f.hdr.flags & TB_F_END);
        tb_frame_free(&f);
        if (end)
            break;
    }
    CHECK(seq == 3000, "events %u", seq);
    CHECK(eagain > 0, "provider throttled (eagain %u)", eagain);
    int hw = stat_value(&c, "bus", "high_water");
    CHECK(hw > 0 && hw <= (int) TB_WINDOW, "queued high water %d", hw);
    tb_close(&c);
    printf("INFO slow-reader events=%u eagain=%u high_water=%d\n", seq, eagain, hw);
    pass("slow");
}

static int child_work(int index) {
    struct tb_conn c;
    if (tb_open(&c) < 0)
        return 2;
    char params[64];
    for (int round = 0; round < 20; round++) {
        for (uint32_t k = 0; k < 8; k++) {
            snprintf(params, sizeof(params), "{\"p\":%d,\"r\":%d,\"k\":%u}", index, round, k);
            if (tb_open_chan(&c, "test.echo", "ping", params, strlen(params), TB_F_CALL, 0) < 0)
                return 3;
        }
        for (int k = 0; k < 8; k++) {
            struct tb_frame f;
            if (tb_recv(&c, &f, tb_now_ms() + 20000) < 0)
                return 4;
            if (f.hdr.type == TB_REPLY && !strstr((char *) f.payload, "\"p\":"))
                return 5;
            if (f.hdr.type != TB_REPLY)
                k--;
            tb_frame_free(&f);
        }
    }
    // A stream of 128 KiB with credit handling.
    uint32_t s = (uint32_t) tb_open_chan(&c, "test.echo", "stream", NULL, 0, 0, 0);
    static uint8_t buf[4096];
    size_t sent = 0, got = 0, total = 128 * 1024;
    uint32_t credit = TB_WINDOW;
    while (got < total) {
        while (sent < total && credit >= sizeof(buf)) {
            memset(buf, (int) (sent / sizeof(buf)), sizeof(buf));
            if (tb_send(&c, TB_DATA, 0, s, 0, buf, sizeof(buf)) < 0)
                return 6;
            sent += sizeof(buf);
            credit -= sizeof(buf);
        }
        struct tb_frame f;
        if (tb_recv(&c, &f, tb_now_ms() + 20000) < 0)
            return 7;
        if (f.hdr.type == TB_CREDIT)
            credit += f.hdr.arg;
        if (f.hdr.type == TB_DATA) {
            for (size_t i = 0; i < f.hdr.len; i++)
                if (f.payload[i] != (uint8_t) ((got + i) / sizeof(buf)))
                    return 8;
            got += f.hdr.len;
            tb_send(&c, TB_CREDIT, 0, s, f.hdr.len, NULL, 0);
        }
        tb_frame_free(&f);
    }
    tb_close(&c);
    return 0;
}

static void t_concurrent(void) {
    enum { N = 6 };
    pid_t pids[N];
    for (int i = 0; i < N; i++) {
        pids[i] = fork();
        if (pids[i] == 0)
            _exit(child_work(i));
    }
    for (int i = 0; i < N; i++) {
        int status;
        waitpid(pids[i], &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child %d status %d", i, status);
    }
    pass("concurrent");
}

static void t_fork(void) {
    struct tb_conn c;
    conn_open(&c);
    struct tb_frame r;
    CHECK(tb_call(&c, "test.echo", "ping", "{\"who\":\"parent\"}", 16, 0, 5000, &r) == 0, "parent call");
    tb_frame_free(&r);
    pid_t pid = fork();
    if (pid == 0) {
        // The inherited connection works in the child; the policy sees the
        // child's pid (the host test checks the policy log).
        struct tb_frame cr;
        char params[64];
        snprintf(params, sizeof(params), "{\"who\":\"child\",\"pid\":%d}", (int) getpid());
        c.next_chan = 1000;
        int err = tb_call(&c, "test.echo", "ping", params, strlen(params), 0, 5000, &cr);
        printf("INFO fork-child-pid %d\n", (int) getpid());
        fflush(stdout);
        _exit(err == 0 && strcmp((char *) cr.payload, params) == 0 ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child call status %d", status);
    CHECK(tb_call(&c, "test.echo", "ping", "{\"after\":1}", 11, 0, 5000, &r) == 0, "parent after child exit");
    tb_frame_free(&r);
    tb_close(&c);
    pass("fork");
}

static void t_cloexec(const char *self) {
    int with = open(TB_DEVICE, O_RDWR | O_CLOEXEC);
    int without = open(TB_DEVICE, O_RDWR);
    CHECK(with >= 0 && without >= 0, "open");
    pid_t pid = fork();
    if (pid == 0) {
        char a[16], b[16];
        snprintf(a, sizeof(a), "%d", with);
        snprintf(b, sizeof(b), "%d", without);
        execl(self, self, "check-fds", a, b, (char *) NULL);
        _exit(127);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "exec check status %d", status);
    close(with);
    close(without);
    pass("cloexec");
}

static int check_fds(int with, int without) {
    if (fcntl(with, F_GETFD) != -1 || errno != EBADF)
        return 1;
    struct tb_conn c = {.fd = without, .next_chan = 1};
    struct tb_frame r;
    if (tb_call(&c, "test.echo", "ping", "{}", 2, 0, 5000, &r) != 0)
        return 2;
    return 0;
}

static void t_death(void) {
    struct tb_conn c;
    conn_open(&c);
    int before = stat_value(&c, "test.echo", "peer_gone");
    int p[2];
    CHECK(pipe(p) == 0, "pipe");
    pid_t pid = fork();
    if (pid == 0) {
        struct tb_conn d;
        if (tb_open(&d) < 0)
            _exit(1);
        tb_open_chan(&d, "test.echo", "stream", NULL, 0, 0, 0);
        tb_open_chan(&d, "test.echo", "tick", "{\"interval_ms\":20,\"count\":100000}", 33, 0, 0);
        tb_open_chan(&d, "test.echo", "hang", "{}", 2, TB_F_CALL, 0);
        struct tb_frame f;
        tb_recv(&d, &f, tb_now_ms() + 5000); // something came back: all opened
        usleep(200000);
        write(p[1], "x", 1);
        for (;;)
            pause();
    }
    char x;
    CHECK(read(p[0], &x, 1) == 1, "child ready");
    kill(pid, SIGKILL);
    int status;
    waitpid(pid, &status, 0);
    int after = before;
    for (int i = 0; i < 200 && after < before + 3; i++) {
        usleep(20000);
        after = stat_value(&c, "test.echo", "peer_gone");
    }
    CHECK(after == before + 3, "providers told of 3 channels, got %d", after - before);
    tb_close(&c);
    pass("death");
}

static void t_poll(void) {
    struct tb_conn c;
    conn_open(&c);
    struct pollfd pfd = {.fd = c.fd, .events = POLLIN | POLLOUT};
    CHECK(poll(&pfd, 1, 0) == 1 && pfd.revents == POLLOUT, "idle: writable only (%#x)", pfd.revents);
    uint32_t ch = (uint32_t) tb_open_chan(&c, "test.echo", "sleep", "{\"ms\":150}", 10, TB_F_CALL, 0);
    pfd.events = POLLIN;
    int64_t t0 = tb_now_ms();
    CHECK(poll(&pfd, 1, 0) == 0, "nothing to read yet");
    CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN), "readable after the reply");
    int64_t took = tb_now_ms() - t0;
    CHECK(took >= 100, "poll waited %lld ms", (long long) took);
    struct tb_frame f;
    CHECK(recv_end(&c, ch, &f, 1000) == 0, "reply");
    tb_frame_free(&f);
    // Nonblocking read on an empty connection.
    fcntl(c.fd, F_SETFL, O_NONBLOCK);
    uint8_t b[16];
    CHECK(read(c.fd, b, sizeof(b)) == -1 && errno == EAGAIN, "EAGAIN when empty");
    tb_close(&c);
    pass("poll");
}

static void on_alarm(int sig) {
    (void) sig;
}

static void t_eintr(void) {
    struct tb_conn c;
    conn_open(&c);
    struct sigaction sa = {0};
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    tb_open_chan(&c, "test.echo", "hang", "{}", 2, TB_F_CALL, 0);
    alarm(1);
    uint8_t b[16];
    ssize_t n = read(c.fd, b, sizeof(b));
    CHECK(n == -1 && errno == EINTR, "blocked read interrupted (n=%zd errno=%d)", n, errno);
    tb_close(&c);
    pass("eintr");
}

static void t_perf(void) {
    struct tb_conn c;
    conn_open(&c);
    struct tb_frame r;
    for (int i = 0; i < 20; i++) {
        tb_call(&c, "test.echo", "ping", "{}", 2, 0, 5000, &r);
        tb_frame_free(&r);
    }
    int n = 1000;
    int64_t t0 = tb_now_ms();
    for (int i = 0; i < n; i++) {
        CHECK(tb_call(&c, "test.echo", "ping", "{\"x\":1}", 7, 0, 5000, &r) == 0, "ping %d", i);
        tb_frame_free(&r);
    }
    int64_t dt = tb_now_ms() - t0;
    printf("INFO perf call-roundtrip-us %.1f (n=%d)\n", dt * 1000.0 / n, n);
    // Stream echo throughput.
    uint32_t s = (uint32_t) tb_open_chan(&c, "test.echo", "stream", NULL, 0, 0, 0);
    static uint8_t buf[16384];
    size_t total = 16u << 20, sent = 0, got = 0;
    uint32_t credit = TB_WINDOW;
    t0 = tb_now_ms();
    while (got < total) {
        while (sent < total && credit >= sizeof(buf)) {
            CHECK(tb_send(&c, TB_DATA, 0, s, 0, buf, sizeof(buf)) == 0, "send");
            sent += sizeof(buf);
            credit -= sizeof(buf);
        }
        struct tb_frame f;
        CHECK(tb_recv(&c, &f, tb_now_ms() + 30000) == 0, "recv");
        if (f.hdr.type == TB_CREDIT)
            credit += f.hdr.arg;
        if (f.hdr.type == TB_DATA) {
            got += f.hdr.len;
            tb_send(&c, TB_CREDIT, 0, s, f.hdr.len, NULL, 0);
        }
        tb_frame_free(&f);
    }
    dt = tb_now_ms() - t0;
    printf("INFO perf stream-echo-MiB-per-s %.1f (16 MiB each way, %lld ms)\n",
            dt > 0 ? 16.0 * 1000.0 / dt : 0.0, (long long) dt);
    tb_close(&c);
    pass("perf");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    if (argc == 4 && strcmp(argv[1], "check-fds") == 0)
        return check_fds(atoi(argv[2]), atoi(argv[3]));
    const char *what = argc > 1 ? argv[1] : "all";
    bool all = strcmp(what, "all") == 0;
#define RUN(name, call) if (all || strcmp(what, name) == 0) call
    RUN("ordering", t_ordering());
    RUN("cancel", t_cancel());
    RUN("slow", t_slow());
    RUN("concurrent", t_concurrent());
    RUN("fork", t_fork());
    RUN("cloexec", t_cloexec(argv[0]));
    RUN("death", t_death());
    RUN("poll", t_poll());
    RUN("eintr", t_eintr());
    RUN("perf", t_perf());
    printf("%s failures=%d\n", failures ? "HOSTBUS_GUEST_FAIL" : "HOSTBUS_GUEST_PASS", failures);
    return failures ? 1 : 0;
}
