// Deterministic fuzzer for the host bus frame parser and admission path.
// Feeds valid, mutated and random frames through the device's write in random
// chunk sizes, interleaved with partial reads and early closes. Build with
// sanitizers to catch memory errors; the run checks that every channel a
// provider accepted is also closed. Usage: fuzz [ITERATIONS] [SEED]
#include <pthread.h>
#include "tests/arm64/hostbus/harness.h"
#include "tests/arm64/hostbus/test-providers.h"

static uint64_t rng_state;
static bool dirty; // this connection gets malformed frames too
static uint32_t next_chan;

static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return rng_state = x;
}

static unsigned rn(unsigned n) {
    return n ? (unsigned) (rnd() % n) : 0;
}

static const char *services[] = {"test.echo", "bus", "no.such", "test.echo"};
static const char *methods[] = {"ping", "hang", "stream", "tick", "flood", "list", "stats", "lifecycle", "sleep", "x y"};

// Appends one frame (possibly malformed) to buf. Returns bytes appended.
static size_t gen_frame(uint8_t *buf, size_t cap) {
    uint8_t payload[1024];
    size_t plen = 0;
    struct tb_hdr h = {TB_VERSION, 0, 0, 1 + rn(8), 0, 0};
    switch (rn(dirty ? 8 : 7)) {
        case 0:
        case 1: {
            h.type = TB_OPEN;
            h.flags = rn(3) ? TB_F_CALL : 0;
            if (rn(5) == 0)
                h.flags |= TB_F_BINARY;
            const char *s = services[rn(4)], *m = methods[rn(10)];
            plen = (size_t) snprintf((char *) payload, sizeof(payload), "%s%c%s%c", s, 0, m, 0);
            if (strcmp(m, "sleep") == 0)
                plen += (size_t) snprintf((char *) payload + plen, sizeof(payload) - plen, "{\"ms\":%u}", rn(5));
            else if (strcmp(m, "tick") == 0 || strcmp(m, "flood") == 0)
                plen += (size_t) snprintf((char *) payload + plen, sizeof(payload) - plen,
                        "{\"interval_ms\":1,\"count\":%u,\"size\":%u}", rn(50), rn(130));
            h.arg = rn(4) == 0 ? rn(20) : 0;
            if (!dirty)
                h.chan = next_chan++;
            break;
        }
        case 2:
            h.type = TB_REQUEST;
            h.arg = dirty ? rn(4) : 1 + rn(4);
            plen = (size_t) snprintf((char *) payload, sizeof(payload), "%s%c{}", rn(2) ? "count" : "other", 0);
            break;
        case 3:
            h.type = TB_DATA;
            plen = rn(3) == 0 ? rn(1024) : rn(64);
            if (!dirty)
                h.chan = next_chan > 1 ? next_chan - 1 - rn(next_chan > 3 ? 3 : next_chan - 1) : 1;
            for (size_t i = 0; i < plen; i++)
                payload[i] = (uint8_t) rnd();
            if (rn(6) == 0)
                h.flags = TB_F_EOF;
            break;
        case 4:
            h.type = TB_CREDIT;
            h.arg = rn(8) == 0 ? (uint32_t) rnd() : 1 + rn(70000);
            break;
        case 5:
            h.type = TB_CANCEL;
            h.arg = rn(3);
            break;
        case 6:
            h.type = TB_CLOSE;
            break;
        default:
            h.type = (uint8_t) rn(12);
            h.flags = (uint16_t) rnd();
            h.arg = (uint32_t) rnd();
            plen = rn(40);
            for (size_t i = 0; i < plen; i++)
                payload[i] = (uint8_t) rnd();
            break;
    }
    h.len = (uint32_t) plen;
    if (TB_HDR_SIZE + plen > cap)
        return 0;
    tb_hdr_encode(buf, &h);
    memcpy(buf + TB_HDR_SIZE, payload, plen);
    size_t n = TB_HDR_SIZE + plen;
    // Mutations: flip bytes, lie about the length, truncate.
    unsigned m = dirty ? rn(10) : 10;
    if (m == 0)
        buf[rn((unsigned) n)] ^= (uint8_t) (1u << rn(8));
    else if (m == 1)
        tb_put32(buf + 12, rn(8) == 0 ? (uint32_t) rnd() : (uint32_t) plen + rn(8));
    else if (m == 2 && n > 1)
        n -= 1 + rn((unsigned) n - 1);
    return n;
}

static void parser_only(unsigned rounds) {
    uint8_t b[TB_HDR_SIZE + 80];
    for (unsigned i = 0; i < rounds; i++) {
        for (size_t j = 0; j < sizeof(b); j++)
            b[j] = (uint8_t) rnd();
        if (rn(2))
            b[0] = TB_VERSION;
        struct tb_hdr h;
        tb_hdr_decode(&h, b);
        (void) tb_check_guest_hdr(&h);
        size_t off;
        (void) tb_split_name(b + TB_HDR_SIZE, rn(80), &off);
    }
}

int main(int argc, char **argv) {
    unsigned iterations = argc > 1 ? (unsigned) strtoul(argv[1], NULL, 10) : 3000;
    rng_state = argc > 2 ? strtoull(argv[2], NULL, 10) : 0x9e3779b97f4a7c15ull;
    if (rng_state == 0)
        rng_state = 1;
    CHECK(hostbus_init() == 0, "init");
    CHECK(test_echo_register() == 0, "register");
    test_policy_install();
    // Deferred decisions with random timing, including inside the callback.
    setenv("HOSTBUS_TEST_DEFER", "test.echo/ping,test.echo/stream,test.echo/tick", 1);
    setenv("HOSTBUS_TEST_DEFER_MS", "random", 1);
    parser_only(200000);

    static uint8_t stream[1 << 16];
    static uint8_t rbuf[70000];
    unsigned long frames = 0, protocol_errors = 0, bytes_read = 0;
    for (unsigned it = 0; it < iterations; it++) {
        struct fd *fd = h_open(true);
        dirty = rn(2) == 0;
        next_chan = 1;
        size_t len = 0;
        unsigned nframes = 1 + rn(24);
        for (unsigned i = 0; i < nframes; i++) {
            size_t n = gen_frame(stream + len, sizeof(stream) - len);
            if (n == 0)
                break;
            len += n;
            frames++;
        }
        size_t off = 0;
        bool broken = false;
        while (off < len) {
            size_t chunk = 1 + rn(rn(4) == 0 ? (unsigned) (len - off) : 40);
            if (chunk > len - off)
                chunk = len - off;
            ssize_t r = h_write(fd, stream + off, chunk);
            if (r == _EPROTO) {
                protocol_errors++;
                broken = true;
                break;
            }
            if (r == _EAGAIN) {
                // Reply slots full: read a little, then skip ahead.
                ssize_t rr = fd->ops->read(fd, rbuf, 1 + rn(sizeof(rbuf) - 1));
                if (rr > 0)
                    bytes_read += (unsigned long) rr;
                if (rn(3) == 0)
                    break;
                continue;
            }
            CHECK(r >= 0 && (size_t) r <= chunk, "write returned %zd for %zu", r, chunk);
            off += (size_t) r;
            if (rn(4) == 0) {
                ssize_t rr = fd->ops->read(fd, rbuf, 1 + rn(rn(2) ? 64 : sizeof(rbuf) - 1));
                CHECK(rr >= 0 || rr == _EAGAIN, "read returned %zd", rr);
                if (rr > 0)
                    bytes_read += (unsigned long) rr;
            }
            (void) fd->ops->poll(fd);
            if (rn(200) == 0)
                break; // close with frames in flight
        }
        if (rn(3) == 0) {
            hostbus_suspend();
            hostbus_resume();
        }
        // Drain a little of what the providers produced.
        for (int k = 0; k < (int) rn(4); k++) {
            ssize_t rr = fd->ops->read(fd, rbuf, sizeof(rbuf));
            if (rr > 0)
                bytes_read += (unsigned long) rr;
            if (rr == 0)
                CHECK(broken || fd->ops->poll(fd) & POLL_HUP, "end of file only after a break");
        }
        h_close(fd);
    }
    // Every channel a provider accepted must be closed exactly once.
    for (int i = 0; i < 1000; i++) {
        if (atomic_load(&test_stats.opened) == atomic_load(&test_stats.closed))
            break;
        h_sleep_ms(5);
    }
    CHECK(atomic_load(&test_stats.opened) == atomic_load(&test_stats.closed),
            "opened %d closed %d", atomic_load(&test_stats.opened), atomic_load(&test_stats.closed));
    // Every byte charged to the bus budget is given back.
    for (int i = 0; i < 1000 && hostbus_bytes_in_use() != 0; i++)
        h_sleep_ms(5);
    CHECK(hostbus_bytes_in_use() == 0, "budget still charged: %zu", hostbus_bytes_in_use());
    printf("hostbus-fuzz-ok iterations=%u frames=%lu protocol_errors=%lu bytes_read=%lu opened=%d\n",
            iterations, frames, protocol_errors, bytes_read, atomic_load(&test_stats.opened));
    return 0;
}
