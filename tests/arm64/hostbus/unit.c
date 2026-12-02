// Unit tests of the host bus: wire format, admission, reply slots, credit,
// cancellation, timeouts, policy (deny, defer), events, lifecycle and
// connection teardown. Drives kernel/hostbus.c through its device operations.
// Prints "hostbus-unit-ok" on success.
#include <pthread.h>
#include <unistd.h>
#include "kernel/task.h"
#include "tests/arm64/hostbus/harness.h"
#include "tests/arm64/hostbus/test-providers.h"

static void test_wire(void) {
    uint8_t buf[TB_HDR_SIZE];
    struct tb_hdr h = {TB_VERSION, TB_OPEN, TB_F_CALL, 0x01020304, 0xa0b0c0d0, 77}, d;
    tb_hdr_encode(buf, &h);
    CHECK(buf[0] == 1 && buf[1] == TB_OPEN && buf[2] == 1 && buf[3] == 0, "header bytes");
    CHECK(buf[4] == 4 && buf[7] == 1 && buf[8] == 0xd0 && buf[12] == 77, "little endian");
    tb_hdr_decode(&d, buf);
    CHECK(memcmp(&h, &d, sizeof(h)) == 0, "round trip");
    CHECK(tb_check_guest_hdr(&h) == 0, "valid open");
    struct tb_hdr bad = h;
    bad.version = 2;
    CHECK(tb_check_guest_hdr(&bad) < 0, "version");
    bad = h; bad.chan = 0;
    CHECK(tb_check_guest_hdr(&bad) < 0, "channel 0");
    bad = h; bad.len = TB_MAX_PAYLOAD + 1;
    CHECK(tb_check_guest_hdr(&bad) < 0, "length");
    bad = h; bad.type = TB_REPLY;
    CHECK(tb_check_guest_hdr(&bad) < 0, "host-only type");
    bad = h; bad.flags = 0x80;
    CHECK(tb_check_guest_hdr(&bad) < 0, "unknown flag");
    bad = (struct tb_hdr) {TB_VERSION, TB_CREDIT, 0, 1, 0, 0};
    CHECK(tb_check_guest_hdr(&bad) < 0, "zero credit");
    bad = (struct tb_hdr) {TB_VERSION, TB_REQUEST, 0, 1, 0, 4};
    CHECK(tb_check_guest_hdr(&bad) < 0, "request id 0");
    size_t off;
    CHECK(tb_split_name((const uint8_t *) "abc\0rest", 8, &off) == 3 && off == 4, "split");
    CHECK(tb_split_name((const uint8_t *) "a b\0", 4, &off) < 0, "space in name");
    CHECK(tb_split_name((const uint8_t *) "\0x", 2, &off) < 0, "empty name");
    CHECK(tb_split_name((const uint8_t *) "abc", 3, &off) < 0, "missing NUL");
    char longname[80];
    memset(longname, 'a', 64);
    longname[64] = 0;
    CHECK(tb_split_name((const uint8_t *) longname, 65, &off) < 0, "long name");
}

static int error_errno(const struct h_frame *f) {
    const char *p = strstr((const char *) f->payload, "\"errno\":");
    return p ? atoi(p + 8) : -1;
}

static void call_expect(struct fd *fd, uint32_t chan, const char *svc, const char *method,
        const char *params, uint8_t type, int err) {
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, chan, true, svc, method, params, 0) > 0, "write open");
    int r = h_expect(fd, f, chan, type, 3000);
    CHECK(r == 0, "%s %s: expected type %d, got %d (%s)", svc, method, type, r, f->payload);
    CHECK(f->hdr.flags & TB_F_END, "call reply ends the call");
    if (type == TB_ERROR)
        CHECK(error_errno(f) == err, "errno %d, payload %s", err, f->payload);
    if (type == TB_REPLY && params && strcmp(method, "ping") == 0)
        CHECK(strcmp((char *) f->payload, params) == 0, "echo payload %s", f->payload);
    free(f);
}

static void test_default_deny(void) {
    struct fd *fd = h_open(false);
    call_expect(fd, 1, "test.echo", "ping", "{}", TB_ERROR, 13);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 2, true, "bus", "list", NULL, 0) > 0, "list");
    CHECK(h_expect(fd, f, 2, TB_REPLY, 3000) == 0, "bus list allowed without policy");
    CHECK(strstr((char *) f->payload, "\"name\":\"test.echo\"") != NULL, "list names test.echo: %s", f->payload);
    CHECK(strstr((char *) f->payload, "\"kind\":\"stream\"") != NULL, "list has kinds");
    free(f);
    h_close(fd);
}

static void test_calls(void) {
    struct fd *fd = h_open(false);
    call_expect(fd, 1, "test.echo", "ping", "{\"x\":1}", TB_REPLY, 0);
    call_expect(fd, 1, "test.echo", "ping", "{\"reuse\":true}", TB_REPLY, 0); // id reuse after END
    call_expect(fd, 2, "no.such", "ping", "{}", TB_ERROR, 2);
    call_expect(fd, 3, "test.echo", "nothing", "{}", TB_ERROR, 2);
    call_expect(fd, 4, "test.echo", "stream", "{}", TB_ERROR, 22); // kind mismatch
    // Pipelined calls answer out of order: sleep 50 ms, then ping.
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 10, true, "test.echo", "sleep", "{\"ms\":50}", 0) > 0, "sleep");
    CHECK(h_open_chan(fd, 11, true, "test.echo", "ping", "{\"p\":2}", 0) > 0, "ping");
    CHECK(h_recv(fd, f, 3000) == 0 && f->hdr.chan == 11 && f->hdr.type == TB_REPLY, "ping first");
    CHECK(h_recv(fd, f, 3000) == 0 && f->hdr.chan == 10 && f->hdr.type == TB_REPLY, "sleep second");
    CHECK(strstr((char *) f->payload, "\"slept\":50"), "sleep reply");
    // Binary call keeps the flag on the reply.
    uint8_t names[] = "test.echo\0ping\0\x01\x02\x00\x03";
    CHECK(h_frame(fd, TB_OPEN, TB_F_CALL | TB_F_BINARY, 12, 0, names, sizeof(names) - 1) > 0, "bin");
    CHECK(h_expect(fd, f, 12, TB_REPLY, 3000) == 0, "binary reply");
    CHECK((f->hdr.flags & TB_F_BINARY) && f->hdr.len == 4 && f->payload[2] == 0 && f->payload[3] == 3, "bytes");
    free(f);
    h_close(fd);
}

static void test_cancel_timeout(void) {
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    int canceled0 = atomic_load(&test_stats.canceled);
    CHECK(h_open_chan(fd, 1, true, "test.echo", "hang", "{}", 0) > 0, "hang");
    h_sleep_ms(20);
    CHECK(h_frame(fd, TB_CANCEL, 0, 1, 0, NULL, 0) == TB_HDR_SIZE, "cancel");
    CHECK(h_expect(fd, f, 1, TB_ERROR, 3000) == 0 && error_errno(f) == 125, "canceled: %s", f->payload);
    uint64_t t0 = h_now_ms();
    for (int i = 0; i < 300 && atomic_load(&test_stats.canceled) == canceled0; i++)
        h_sleep_ms(5);
    CHECK(atomic_load(&test_stats.canceled) == canceled0 + 1, "provider saw the cancel");
    // Timeout: hang with 60 ms.
    int timeouts0 = atomic_load(&test_stats.timeouts);
    t0 = h_now_ms();
    CHECK(h_open_chan(fd, 2, true, "test.echo", "hang", "{}", 60) > 0, "hang timed");
    CHECK(h_expect(fd, f, 2, TB_ERROR, 3000) == 0 && error_errno(f) == 110, "timeout: %s", f->payload);
    uint64_t took = h_now_ms() - t0;
    CHECK(took >= 55 && took < 2000, "timeout after %llu ms", (unsigned long long) took);
    for (int i = 0; i < 300 && atomic_load(&test_stats.timeouts) == timeouts0; i++)
        h_sleep_ms(5);
    CHECK(atomic_load(&test_stats.timeouts) == timeouts0 + 1, "provider closed with TIMEOUT");
    // Cancel of an unknown channel is ignored.
    CHECK(h_frame(fd, TB_CANCEL, 0, 99, 0, NULL, 0) == TB_HDR_SIZE, "cancel unknown");
    call_expect(fd, 3, "test.echo", "ping", "{}", TB_REPLY, 0);
    free(f);
    h_close(fd);
}

static void test_slots(void) {
    struct fd *fd = h_open(true);
    struct h_frame *f = malloc(sizeof(*f));
    for (uint32_t i = 1; i <= 64; i++)
        CHECK(h_open_chan(fd, i, true, "test.echo", "hang", "{}", 0) > 0, "hang %u", i);
    CHECK(!(fd->ops->poll(fd) & POLL_WRITE), "not writable with every slot taken");
    ssize_t r = h_open_chan(fd, 65, true, "test.echo", "ping", "{}", 0);
    CHECK(r == _EAGAIN, "65th call refused with EAGAIN, got %zd", r);
    // Control frames still pass: cancel call 7.
    CHECK(h_frame(fd, TB_CANCEL, 0, 7, 0, NULL, 0) == TB_HDR_SIZE, "cancel with full slots");
    CHECK(h_expect(fd, f, 7, TB_ERROR, 3000) == 0, "cancel answered");
    CHECK(fd->ops->poll(fd) & POLL_WRITE, "writable after reading the answer");
    call_expect(fd, 65, "test.echo", "ping", "{}", TB_REPLY, 0);
    free(f);
    h_close(fd);
}

static void test_stream(void) {
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 5, false, "test.echo", "stream", "{}", 0) > 0, "open stream");
    // Pipelined data before OPENED.
    static uint8_t data[TB_WINDOW];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t) (i * 7);
    CHECK(h_frame(fd, TB_DATA, 0, 5, 0, data, 40000) > 0, "data 1");
    CHECK(h_frame(fd, TB_DATA, 0, 5, 0, data + 40000, TB_WINDOW - 40000) > 0, "data 2 fills window");
    static uint8_t back[TB_WINDOW];
    size_t got = 0;
    uint32_t credit_from_host = 0;
    bool opened = false;
    while (got < TB_WINDOW) {
        CHECK(h_recv(fd, f, 3000) == 0, "recv echo at %zu", got);
        // CREDIT is synthesized ahead of queued frames, even before OPENED.
        if (f->hdr.type == TB_CREDIT) {
            credit_from_host += f->hdr.arg;
            continue;
        }
        if (f->hdr.type == TB_OPENED) {
            CHECK(!opened && got == 0, "OPENED once, before data");
            opened = true;
            continue;
        }
        CHECK(f->hdr.type == TB_DATA && f->hdr.chan == 5, "type %d", f->hdr.type);
        memcpy(back + got, f->payload, f->hdr.len);
        got += f->hdr.len;
    }
    CHECK(opened, "opened");
    CHECK(memcmp(back, data, TB_WINDOW) == 0, "echo matches");
    // Return credit so the provider can continue, and expect host credit back.
    CHECK(h_frame(fd, TB_CREDIT, 0, 5, TB_WINDOW, NULL, 0) == TB_HDR_SIZE, "credit");
    // Request on the stream.
    uint8_t req[] = "count\0{}";
    CHECK(h_frame(fd, TB_REQUEST, 0, 5, 42, req, sizeof(req) - 1) > 0, "request");
    for (;;) {
        CHECK(h_recv(fd, f, 3000) == 0, "request reply");
        if (f->hdr.type == TB_CREDIT) {
            credit_from_host += f->hdr.arg;
            continue;
        }
        break;
    }
    CHECK(f->hdr.type == TB_REPLY && f->hdr.arg == 42 && strstr((char *) f->payload, "65536"), "count %s", f->payload);
    // Half-close: the provider echoes EOF back.
    CHECK(h_frame(fd, TB_DATA, TB_F_EOF, 5, 0, NULL, 0) == TB_HDR_SIZE, "eof");
    for (;;) {
        CHECK(h_recv(fd, f, 3000) == 0, "eof echo");
        if (f->hdr.type == TB_CREDIT) {
            credit_from_host += f->hdr.arg;
            continue;
        }
        break;
    }
    CHECK(f->hdr.type == TB_DATA && (f->hdr.flags & TB_F_EOF), "host eof");
    CHECK(credit_from_host == TB_WINDOW, "host returned %u credit", credit_from_host);
    CHECK(h_frame(fd, TB_CLOSE, 0, 5, 0, NULL, 0) == TB_HDR_SIZE, "close");
    CHECK(h_expect(fd, f, 5, TB_CLOSE, 3000) == 0 && (f->hdr.flags & TB_F_END), "close ack");
    free(f);
    h_close(fd);
}

static void test_credit_violation(void) {
    struct fd *fd = h_open(false);
    static uint8_t data[TB_WINDOW];
    CHECK(h_open_chan(fd, 1, false, "test.echo", "stream", "{}", 0) > 0, "open");
    // One write: the provider cannot return credit between the two frames.
    static uint8_t two[2 * TB_HDR_SIZE + TB_WINDOW + 1];
    struct tb_hdr h1 = {TB_VERSION, TB_DATA, 0, 1, 0, TB_WINDOW}, h2 = {TB_VERSION, TB_DATA, 0, 1, 0, 1};
    tb_hdr_encode(two, &h1);
    memcpy(two + TB_HDR_SIZE, data, TB_WINDOW);
    tb_hdr_encode(two + TB_HDR_SIZE + TB_WINDOW, &h2);
    ssize_t r = h_write(fd, two, sizeof(two));
    CHECK(r == TB_HDR_SIZE + TB_WINDOW, "first frame written, got %zd", r);
    r = h_write(fd, two, 1);
    CHECK(r == _EPROTO, "beyond credit is a protocol error, got %zd", r);
    CHECK(fd->ops->poll(fd) & POLL_HUP, "broken connection reports HUP");
    struct h_frame *f = malloc(sizeof(*f));
    // Read whatever was queued, then end of file.
    int e;
    while ((e = h_recv(fd, f, 1000)) == 0)
        ;
    CHECK(e == -1, "end of file after break, got %d", e);
    free(f);
    h_close(fd);
}

static void test_malformed(void) {
    const uint8_t cases[][TB_HDR_SIZE + 8] = {
        {2, TB_OPEN, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 'a', 0, 'b', 0},
        {1, 99, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, TB_OPEN, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 'a', 0, 'b', 0},
        {1, TB_OPEN, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 'a', ' ', 'b', 0},
        {1, TB_DATA, 0x10, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, TB_OPEN, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0x7f},
    };
    const size_t lens[] = {20, 16, 20, 20, 16, 16};
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        struct fd *fd = h_open(true);
        ssize_t r = h_write(fd, cases[i], lens[i]);
        if (r > 0) // header accepted, payload judged after
            r = h_write(fd, cases[i], 1);
        CHECK(r == _EPROTO, "case %zu: got %zd", i, r);
        h_close(fd);
    }
    // Duplicate channel id while open.
    struct fd *fd = h_open(false);
    CHECK(h_open_chan(fd, 1, true, "test.echo", "hang", "{}", 0) > 0, "first");
    CHECK(h_open_chan(fd, 1, true, "test.echo", "hang", "{}", 0) == _EPROTO, "duplicate");
    h_close(fd);
}

static void test_events_flood(void) {
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    // 3000 events of ~140 bytes need several credit rounds.
    CHECK(h_open_chan(fd, 1, false, "test.echo", "flood", "{\"count\":3000,\"size\":120}", 0) > 0, "flood");
    CHECK(h_expect(fd, f, 1, TB_OPENED, 3000) == 0, "opened");
    // Slow reader: the provider must fill the window and get -EAGAIN.
    h_sleep_ms(100);
    unsigned seq = 0, pending_credit = 0;
    unsigned eagain = 0;
    for (;;) {
        int r = h_recv(fd, f, 5000);
        CHECK(r == 0, "flood recv at seq %u: %d", seq, r);
        if (f->hdr.type == TB_CLOSE)
            break;
        CHECK(f->hdr.type == TB_EVENT, "event type %d", f->hdr.type);
        unsigned s = (unsigned) strtoul(strstr((char *) f->payload, "\"seq\":") + 6, NULL, 10);
        CHECK(s == seq, "in order: %u vs %u", s, seq);
        seq++;
        const char *e = strstr((char *) f->payload, "\"eagain\":");
        if (e)
            eagain = (unsigned) atoi(e + 9);
        pending_credit += f->hdr.len;
        if (pending_credit >= 16384) {
            h_frame(fd, TB_CREDIT, 0, 1, pending_credit, NULL, 0);
            pending_credit = 0;
        }
    }
    CHECK(seq == 3000, "all events, got %u", seq);
    CHECK(eagain > 0, "provider was throttled (eagain=%u)", eagain);
    // Queue never exceeded one window for this channel.
    CHECK(h_open_chan(fd, 2, true, "bus", "stats", NULL, 0) > 0, "stats");
    CHECK(h_expect(fd, f, 2, TB_REPLY, 3000) == 0, "stats reply");
    const char *hw = strstr((char *) f->payload, "\"high_water\":");
    CHECK(hw && atoi(hw + 13) <= (int) TB_WINDOW, "high water %s", f->payload);
    free(f);
    h_close(fd);
}

static void test_peer_gone(void) {
    int pg0 = atomic_load(&test_stats.peer_gone);
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 1, false, "test.echo", "stream", "{}", 0) > 0, "stream");
    CHECK(h_open_chan(fd, 2, false, "test.echo", "tick", "{\"interval_ms\":5,\"count\":100000}", 0) > 0, "tick");
    CHECK(h_open_chan(fd, 3, true, "test.echo", "hang", "{}", 0) > 0, "hang");
    CHECK(h_expect(fd, f, 1, TB_OPENED, 3000) == 0, "opened");
    h_sleep_ms(30);
    h_close(fd); // last descriptor gone, frames unread
    for (int i = 0; i < 400 && atomic_load(&test_stats.peer_gone) < pg0 + 3; i++)
        h_sleep_ms(5);
    CHECK(atomic_load(&test_stats.peer_gone) == pg0 + 3, "three channels closed with PEER_GONE: %d",
            atomic_load(&test_stats.peer_gone) - pg0);
    free(f);
}

static void test_lifecycle(void) {
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    int s0 = atomic_load(&test_stats.suspends), r0 = atomic_load(&test_stats.resumes);
    CHECK(h_open_chan(fd, 1, false, "bus", "lifecycle", NULL, 0) > 0, "subscribe");
    CHECK(h_expect(fd, f, 1, TB_OPENED, 3000) == 0, "opened");
    hostbus_suspend();
    CHECK(h_expect(fd, f, 1, TB_EVENT, 3000) == 0 && strstr((char *) f->payload, "\"suspend\""), "suspend %s", f->payload);
    hostbus_resume();
    hostbus_suspend();
    hostbus_resume();
    // Coalesced: the next event is the latest state.
    CHECK(h_expect(fd, f, 1, TB_EVENT, 3000) == 0 && strstr((char *) f->payload, "\"resume\""), "resume %s", f->payload);
    CHECK(strstr((char *) f->payload, "\"seq\":"), "seq present");
    for (int i = 0; i < 400 && atomic_load(&test_stats.resumes) < r0 + 2; i++)
        h_sleep_ms(5);
    CHECK(atomic_load(&test_stats.suspends) == s0 + 2 && atomic_load(&test_stats.resumes) == r0 + 2, "providers told");
    free(f);
    h_close(fd);
}

static void test_policy_paths(void) {
    struct fd *fd = h_open(false);
    setenv("HOSTBUS_TEST_DENY", "test.echo/ping,test.echo/stream/count", 1);
    call_expect(fd, 1, "test.echo", "ping", "{}", TB_ERROR, 13);
    call_expect(fd, 2, "test.echo", "sleep", "{\"ms\":1}", TB_REPLY, 0);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 3, false, "test.echo", "stream", "{}", 0) > 0, "stream");
    uint8_t req[] = "count\0";
    CHECK(h_frame(fd, TB_REQUEST, 0, 3, 9, req, sizeof(req) - 1) > 0, "request");
    CHECK(h_expect(fd, f, 3, TB_ERROR, 3000) == 0 && f->hdr.arg == 9 && error_errno(f) == 13, "request denied");
    unsetenv("HOSTBUS_TEST_DENY");
    // Deferred decision: data pipelined behind the open stays in order.
    setenv("HOSTBUS_TEST_DEFER", "test.echo/stream", 1);
    CHECK(h_open_chan(fd, 4, false, "test.echo", "stream", "{}", 0) > 0, "deferred stream");
    CHECK(h_frame(fd, TB_DATA, 0, 4, 0, "abc", 3) > 0, "data behind deferral");
    CHECK(h_frame(fd, TB_DATA, 0, 4, 0, "def", 3) > 0, "more data");
    CHECK(h_expect(fd, f, 4, TB_OPENED, 3000) == 0, "opened after defer");
    char got[8] = {0};
    size_t n = 0;
    while (n < 6) {
        CHECK(h_recv(fd, f, 3000) == 0, "data");
        if (f->hdr.type == TB_DATA && f->hdr.chan == 4) {
            memcpy(got + n, f->payload, f->hdr.len);
            n += f->hdr.len;
        }
    }
    CHECK(strcmp(got, "abcdef") == 0, "order kept: %s", got);
    // Deferred, then closed before the decision: no provider open.
    int opened0 = atomic_load(&test_stats.opened);
    CHECK(h_open_chan(fd, 5, false, "test.echo", "stream", "{}", 0) > 0, "deferred 2");
    CHECK(h_frame(fd, TB_CLOSE, 0, 5, 0, NULL, 0) == TB_HDR_SIZE, "close early");
    CHECK(h_expect(fd, f, 5, TB_CLOSE, 3000) == 0, "close answered");
    h_sleep_ms(60);
    CHECK(atomic_load(&test_stats.opened) == opened0, "provider never opened the closed channel");
    unsetenv("HOSTBUS_TEST_DEFER");
    free(f);
    h_close(fd);
}

struct worker_arg {
    int index;
    int failures;
};

static void *worker(void *p) {
    struct worker_arg *a = p;
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    for (int round = 0; round < 50; round++) {
        for (uint32_t c = 1; c <= 8; c++) {
            char params[64];
            snprintf(params, sizeof(params), "{\"w\":%d,\"r\":%d,\"c\":%u}", a->index, round, c);
            if (h_open_chan(fd, c, true, "test.echo", "ping", params, 0) <= 0)
                a->failures++;
        }
        unsigned seen = 0;
        while (seen != 0x1fe) {
            if (h_recv(fd, f, 5000) != 0) {
                a->failures++;
                break;
            }
            if (f->hdr.type != TB_REPLY) {
                a->failures++;
                continue;
            }
            char params[64];
            snprintf(params, sizeof(params), "{\"w\":%d,\"r\":%d,\"c\":%u}", a->index, round, f->hdr.chan);
            if (strcmp((char *) f->payload, params) != 0)
                a->failures++;
            seen |= 1u << f->hdr.chan;
        }
    }
    free(f);
    h_close(fd);
    return NULL;
}

static void test_concurrency(void) {
    pthread_t t[8];
    struct worker_arg a[8];
    for (int i = 0; i < 8; i++) {
        a[i] = (struct worker_arg) {i, 0};
        pthread_create(&t[i], NULL, worker, &a[i]);
    }
    for (int i = 0; i < 8; i++) {
        pthread_join(t[i], NULL);
        CHECK(a[i].failures == 0, "worker %d failures %d", i, a[i].failures);
    }
}


// --- Review findings H1 to H5 ---

struct sleeper {
    struct fd *fd;
    bool write;
    ssize_t result;
};

static void *sleeper_main(void *arg) {
    struct sleeper *s = arg;
    uint8_t buf[64];
    if (s->write)
        s->result = h_open_chan(s->fd, 65, true, "test.echo", "ping", "{}", 0);
    else
        s->result = s->fd->ops->read(s->fd, buf, sizeof(buf));
    return NULL;
}

// H1: closing the descriptor wakes every thread blocked in read or write on
// it; they leave with EBADF before the descriptor is freed (ASan in CI).
static void test_close_wakes_sleepers(void) {
    for (int round = 0; round < 20; round++) {
        struct fd *fd = h_open(false);
        for (uint32_t i = 1; i <= 64; i++)
            CHECK(h_open_chan(fd, i, true, "test.echo", "hang", "{}", 0) > 0, "hang %u", i);
        struct sleeper s[5];
        pthread_t t[5];
        for (int i = 0; i < 5; i++) {
            s[i] = (struct sleeper) {fd, i >= 3, 0};
            pthread_create(&t[i], NULL, sleeper_main, &s[i]);
        }
        // Let them block, then close. As in the kernel, the descriptor's
        // memory outlives calls in progress; the bus must not touch it after
        // close returns, and must not leave anyone asleep.
        h_sleep_ms(30 + (unsigned) (round % 4) * 10);
        fd->ops->close(fd);
        for (int i = 0; i < 5; i++) {
            pthread_join(t[i], NULL);
            CHECK(s[i].result == _EBADF, "round %d sleeper %d (%s) got %zd", round, i,
                    s[i].write ? "write" : "read", s[i].result);
        }
        free(fd);
    }
}

// H2: decisions completed inside the policy callback, at once from another
// thread, or after a random delay are never lost.
static void test_defer_timing(void) {
    setenv("HOSTBUS_TEST_DEFER", "test.echo/ping,test.echo/stream", 1);
    const char *modes[] = {"sync", "0", "random"};
    int sync0 = atomic_load(&test_stats.sync_decisions);
    struct h_frame *f = malloc(sizeof(*f));
    for (size_t m = 0; m < 3; m++) {
        setenv("HOSTBUS_TEST_DEFER_MS", modes[m], 1);
        struct fd *fd = h_open(false);
        for (uint32_t i = 1; i <= 150; i++) {
            char params[32];
            snprintf(params, sizeof(params), "{\"i\":%u}", i);
            CHECK(h_open_chan(fd, i, true, "test.echo", "ping", params, 0) > 0, "ping");
            CHECK(h_expect(fd, f, i, TB_REPLY, 3000) == 0, "mode %s call %u answered", modes[m], i);
        }
        CHECK(h_open_chan(fd, 999, false, "test.echo", "stream", "{}", 0) > 0, "stream");
        CHECK(h_frame(fd, TB_DATA, 0, 999, 0, "xyz", 3) > 0, "pipelined data");
        for (;;) {
            CHECK(h_recv(fd, f, 3000) == 0, "mode %s stream echo", modes[m]);
            if (f->hdr.type == TB_DATA && f->hdr.chan == 999)
                break;
        }
        h_close(fd);
    }
    CHECK(atomic_load(&test_stats.sync_decisions) > sync0 + 150, "synchronous decisions ran");
    unsetenv("HOSTBUS_TEST_DEFER");
    unsetenv("HOSTBUS_TEST_DEFER_MS");
    free(f);
}

// H3: empty DATA is a protocol error, and queued work is bounded even while
// a decision keeps a channel's items parked.
static void test_work_bound(void) {
    struct fd *fd = h_open(true);
    CHECK(h_open_chan(fd, 1, false, "test.echo", "stream", "{}", 0) > 0, "open");
    CHECK(h_frame(fd, TB_DATA, 0, 1, 0, NULL, 0) == _EPROTO, "empty DATA refused");
    h_close(fd);

    setenv("HOSTBUS_TEST_DEFER", "test.echo/stream", 1);
    setenv("HOSTBUS_TEST_DEFER_MS", "400", 1);
    fd = h_open(true);
    CHECK(h_open_chan(fd, 1, false, "test.echo", "stream", "{}", 0) > 0, "deferred open");
    int accepted = 0;
    ssize_t r;
    while ((r = h_frame(fd, TB_DATA, 0, 1, 0, "z", 1)) == TB_HDR_SIZE + 1)
        accepted++;
    CHECK(r == _EAGAIN && accepted == 255, "work cap: %d accepted, then %zd", accepted, r);
    CHECK(!(fd->ops->poll(fd) & POLL_WRITE), "not writable at the cap");
    CHECK(h_frame(fd, TB_CREDIT, 0, 1, 10, NULL, 0) == TB_HDR_SIZE, "CREDIT still accepted");
    uint64_t deadline = h_now_ms() + 3000;
    while ((r = h_frame(fd, TB_DATA, 0, 1, 0, "z", 1)) == _EAGAIN && h_now_ms() < deadline)
        h_sleep_ms(5);
    CHECK(r == TB_HDR_SIZE + 1, "writes resume after the decision, got %zd", r);
    h_close(fd);
    unsetenv("HOSTBUS_TEST_DEFER");
    unsetenv("HOSTBUS_TEST_DEFER_MS");
}

// H4: the process that writes a frame's first byte must write the rest; the
// policy names it.
static void test_frame_identity(void) {
    struct task *a = calloc(1, sizeof(*a)), *b = calloc(1, sizeof(*b));
    a->tgid = a->pid = 4100;
    b->tgid = b->pid = 4200;
    uint8_t frame[64];
    size_t n = 0;
    struct tb_hdr h = {TB_VERSION, TB_OPEN, TB_F_CALL, 1, 0, 0};
    const char payload[] = "test.echo\0ping\0{}";
    h.len = sizeof(payload) - 1;
    tb_hdr_encode(frame, &h);
    memcpy(frame + TB_HDR_SIZE, payload, h.len);
    n = TB_HDR_SIZE + h.len;

    struct fd *fd = h_open(true);
    current = a;
    CHECK(h_write(fd, frame, 10) == 10, "first part by A");
    current = b;
    CHECK(h_write(fd, frame + 10, n - 10) == _EPROTO, "B cannot finish A's frame");
    current = NULL;
    h_close(fd);

    char path[] = "/tmp/hostbus-policy-XXXXXX";
    int tmp = mkstemp(path);
    CHECK(tmp >= 0, "temp file");
    close(tmp);
    setenv("HOSTBUS_TEST_POLICY_LOG", path, 1);
    fd = h_open(true);
    current = a;
    CHECK(h_write(fd, frame, 10) == 10, "first part");
    CHECK(h_write(fd, frame + 10, n - 10) == (ssize_t) (n - 10), "rest by the same process");
    current = NULL;
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_expect(fd, f, 1, TB_REPLY, 3000) == 0, "answered");
    unsetenv("HOSTBUS_TEST_POLICY_LOG");
    FILE *log = fopen(path, "r");
    char line[512];
    bool named = false;
    while (log && fgets(line, sizeof(line), log))
        named |= strstr(line, "test.echo ping call") && strstr(line, "pid=4100 ");
    if (log)
        fclose(log);
    unlink(path);
    CHECK(named, "the policy saw pid 4100");
    free(f);
    h_close(fd);
    free(a);
    free(b);
}

// H5: a frame blocked at admission in the write that began it is handed
// back, not kept until some later write.
static void test_frame_handed_back(void) {
    struct fd *fd = h_open(true);
    for (uint32_t i = 1; i <= 64; i++)
        CHECK(h_open_chan(fd, i, true, "no.such", "x", "{}", 0) > 0, "error %u", i);
    ssize_t r = h_open_chan(fd, 100, true, "no.such", "x", "{}", 0);
    CHECK(r == _EAGAIN, "65th unread error: EAGAIN, got %zd", r);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_recv(fd, f, 1000) == 0 && f->hdr.type == TB_ERROR, "read one error");
    CHECK(h_open_chan(fd, 100, true, "no.such", "x", "{}", 0) > 0, "accepted after reading");
    free(f);
    h_close(fd);
}

static void test_open_close_balance(void) {
    for (int i = 0; i < 400; i++) {
        if (atomic_load(&test_stats.opened) == atomic_load(&test_stats.closed))
            return;
        h_sleep_ms(5);
    }
    CHECK(0, "opened %d != closed %d", atomic_load(&test_stats.opened), atomic_load(&test_stats.closed));
}


// A deferred decision stays wanted until its channel ends: the app drops a
// queued prompt for a program that canceled, closed or exited.
static _Atomic uint64_t held_token;
static int holding_policy(void *ctx, const struct hostbus_policy_request *r) {
    (void) ctx;
    atomic_store(&held_token, r->token);
    return HOSTBUS_DEFER;
}

static bool wait_waiting(uint64_t token, bool want) {
    for (int i = 0; i < 400; i++) {
        if (hostbus_policy_waiting(token) == want)
            return true;
        h_sleep_ms(5);
    }
    return false;
}

static void test_policy_waiting(void) {
    hostbus_set_policy(holding_policy, NULL);
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    atomic_store(&held_token, 0);
    CHECK(h_open_chan(fd, 1, true, "test.echo", "ping", "{}", 0) > 0, "deferred call");
    for (int i = 0; i < 400 && atomic_load(&held_token) == 0; i++)
        h_sleep_ms(5);
    uint64_t token = atomic_load(&held_token);
    CHECK(token != 0 && hostbus_policy_waiting(token), "parked and wanted");
    CHECK(h_frame(fd, TB_CANCEL, 0, 1, 0, NULL, 0) == TB_HDR_SIZE, "cancel");
    CHECK(h_expect(fd, f, 1, TB_ERROR, 3000) == 0, "canceled");
    CHECK(wait_waiting(token, false), "no longer wanted after cancel");
    CHECK(hostbus_policy_complete(token, HOSTBUS_ALLOW) == -ENOENT, "late decision dropped");
    // The connection's end (the process exited) does the same.
    atomic_store(&held_token, 0);
    CHECK(h_open_chan(fd, 2, true, "test.echo", "ping", "{}", 0) > 0, "deferred call 2");
    for (int i = 0; i < 400 && atomic_load(&held_token) == 0; i++)
        h_sleep_ms(5);
    token = atomic_load(&held_token);
    CHECK(token != 0 && hostbus_policy_waiting(token), "parked 2");
    free(f);
    h_close(fd);
    CHECK(wait_waiting(token, false), "no longer wanted after close");
    test_policy_install();
}

// M2: one byte budget for every connection together. Opening and frames that
// need a new assembly buffer stop at the budget; everything charged is given
// back when the connections close.
static bool wait_bytes(size_t want) {
    for (int i = 0; i < 400; i++) {
        if (hostbus_bytes_in_use() == want)
            return true;
        h_sleep_ms(5);
    }
    return false;
}

static void test_budget(void) {
    CHECK(wait_bytes(0), "nothing charged before: %zu", hostbus_bytes_in_use());
    const size_t conn_charge = 16u << 10, big = TB_MAX_PAYLOAD;
    hostbus_set_budget(3 * conn_charge + 2 * big + 100);
    struct fd *a = h_open(true), *b = h_open(true), *c = h_open(true);
    CHECK(hostbus_bytes_in_use() == 3 * conn_charge, "connections charged: %zu", hostbus_bytes_in_use());
    // Headers of frames whose payload has not arrived: each pins its buffer.
    uint8_t hdr[TB_HDR_SIZE];
    struct tb_hdr h = {TB_VERSION, TB_OPEN, TB_F_CALL, 1, 0, (uint32_t) big};
    tb_hdr_encode(hdr, &h);
    CHECK(h_write(a, hdr, sizeof(hdr)) == TB_HDR_SIZE, "a header");
    CHECK(h_write(b, hdr, sizeof(hdr)) == TB_HDR_SIZE, "b header");
    CHECK(hostbus_bytes_in_use() == 3 * conn_charge + 2 * big, "buffers charged");
    // The third frame does not fit: handed back, not consumed.
    CHECK(h_write(c, hdr, sizeof(hdr)) == _EAGAIN, "over the budget: EAGAIN");
    // A new connection does not fit either.
    struct fd *d = calloc(1, sizeof(*d));
    d->refcount = 1;
    d->ops = &hostbus_dev.fd;
    d->flags = O_RDWR_;
    lock_init(&d->lock);
    lock_init(&d->poll_lock);
    list_init(&d->poll_fds);
    CHECK(hostbus_dev.open(DYN_DEV_MAJOR, DEV_HOSTBUS_MINOR, d) == _ENFILE, "open refused");
    free(d);
    // Frames without payload still pass, so a guest can always cancel.
    struct tb_hdr cancel = {TB_VERSION, TB_CANCEL, 0, 7, 0, 0};
    tb_hdr_encode(hdr, &cancel);
    CHECK(h_write(c, hdr, sizeof(hdr)) == TB_HDR_SIZE, "cancel fits");
    // Closing a gives its bytes back; c's frame then fits.
    h_close(a);
    CHECK(wait_bytes(2 * conn_charge + big), "a given back: %zu", hostbus_bytes_in_use());
    tb_hdr_encode(hdr, &h);
    CHECK(h_write(c, hdr, sizeof(hdr)) == TB_HDR_SIZE, "fits after a closed");
    h_close(b);
    h_close(c);
    CHECK(wait_bytes(0), "all given back: %zu", hostbus_bytes_in_use());
    hostbus_set_budget(0);
}

// A provider can tie its work to the decision that allowed it (the token the
// policy saw), and can end a connection that broke its own rules.
static _Atomic uint64_t seen_policy_token, seen_provider_token;
static int token_policy(void *ctx, const struct hostbus_policy_request *r) {
    (void) ctx;
    atomic_store(&seen_policy_token, r->token);
    return HOSTBUS_ALLOW;
}

static int tokens_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    (void) params;
    (void) len;
    atomic_store(&seen_provider_token, hostbus_chan_policy_token(chan));
    if (strcmp(method, "break") == 0)
        return hostbus_break_connection(chan) == 0 ? 0 : -EIO;
    return hostbus_reply(chan, 0, "{}", 2);
}

static void tokens_close(void *ctx, struct hostbus_chan *chan, int reason) {
    (void) ctx;
    (void) chan;
    (void) reason;
}

static const struct hostbus_method tokens_methods[] = {{"echo", HOSTBUS_CALL}, {"break", HOSTBUS_CALL}};
static const struct hostbus_service_ops tokens_ops = {.open = tokens_open, .close = tokens_close};
static const struct hostbus_service tokens_service = {
    .name = "test.tokens", .version = 1, .methods = tokens_methods, .n_methods = 2, .ops = &tokens_ops,
};

static void test_policy_token_and_break(void) {
    CHECK(hostbus_register(&tokens_service) == 0, "register test.tokens");
    hostbus_set_policy(token_policy, NULL);
    struct fd *fd = h_open(false);
    struct h_frame *f = malloc(sizeof(*f));
    CHECK(h_open_chan(fd, 1, true, "test.tokens", "echo", "{}", 0) > 0, "echo");
    CHECK(h_expect(fd, f, 1, TB_REPLY, 3000) == 0, "echo reply");
    CHECK(atomic_load(&seen_policy_token) != 0 &&
            atomic_load(&seen_provider_token) == atomic_load(&seen_policy_token), "the provider sees the token");
    CHECK(h_open_chan(fd, 2, true, "test.tokens", "echo", "{}", 0) > 0, "echo 2");
    CHECK(h_expect(fd, f, 2, TB_REPLY, 3000) == 0, "echo 2 reply");
    CHECK(atomic_load(&seen_provider_token) == atomic_load(&seen_policy_token), "each open its own token");
    // Breaking the connection: everything closes, writes fail, reads end.
    CHECK(h_open_chan(fd, 3, true, "test.tokens", "break", "{}", 0) > 0, "break");
    int r = 0;
    for (int i = 0; i < 20 && r == 0; i++)
        r = h_recv(fd, f, 3000);
    CHECK(r != 0, "end of file after the break");
    CHECK(h_open_chan(fd, 4, true, "test.tokens", "echo", "{}", 0) == _EPROTO, "writes refused after the break");
    free(f);
    h_close(fd);
    test_policy_install();
}

int main(void) {
    CHECK(hostbus_init() == 0, "init");
    CHECK(test_echo_register() == 0, "register");
    CHECK(test_echo_register() == -EEXIST, "duplicate register");
    test_wire();
    test_default_deny();
    test_policy_install();
    test_calls();
    test_cancel_timeout();
    test_slots();
    test_stream();
    test_credit_violation();
    test_malformed();
    test_events_flood();
    test_peer_gone();
    test_lifecycle();
    test_policy_paths();
    test_concurrency();
    test_close_wakes_sleepers();
    test_defer_timing();
    test_work_bound();
    test_frame_identity();
    test_frame_handed_back();
    test_open_close_balance();
    test_policy_waiting();
    test_policy_token_and_break();
    test_budget();
    test_open_close_balance();
    CHECK(wait_bytes(0), "every charge given back: %zu", hostbus_bytes_in_use());
    printf("hostbus-unit-ok opened=%d closed=%d policy_calls=%d\n", atomic_load(&test_stats.opened),
            atomic_load(&test_stats.closed), atomic_load(&test_stats.policy_calls));
    return 0;
}
