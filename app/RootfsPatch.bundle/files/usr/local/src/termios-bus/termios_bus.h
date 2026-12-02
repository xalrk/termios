// Host bus wire format and a small header-only client for guest programs.
// See docs/HOST_BUS.md. The kernel includes this file with
// TERMIOS_BUS_WIRE_ONLY defined, so the two sides share one definition.
//
// Guest use: #include "termios_bus.h", then tb_open(), tb_call(), ...
// Every function returns a negative errno value on failure.
#ifndef TERMIOS_BUS_H
#define TERMIOS_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TB_DEVICE "/dev/termios-bus"
#define TB_VERSION 1
#define TB_HDR_SIZE 16
#define TB_MAX_PAYLOAD 65536u
#define TB_MAX_NAME 63
#define TB_WINDOW 65536u

enum tb_type {
    TB_OPEN = 1,
    TB_OPENED = 2,
    TB_REQUEST = 3,
    TB_REPLY = 4,
    TB_DATA = 5,
    TB_EVENT = 6,
    TB_CREDIT = 7,
    TB_CANCEL = 8,
    TB_CLOSE = 9,
    TB_ERROR = 10,
};

#define TB_F_CALL 0x1u
#define TB_F_BINARY 0x2u
#define TB_F_EOF 0x4u
#define TB_F_END 0x8u
#define TB_F_ALL (TB_F_CALL | TB_F_BINARY | TB_F_EOF | TB_F_END)

struct tb_hdr {
    uint8_t version;
    uint8_t type;
    uint16_t flags;
    uint32_t chan;
    uint32_t arg;
    uint32_t len;
};

static inline void tb_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16); p[3] = (uint8_t) (v >> 24);
}
static inline uint32_t tb_get32(const uint8_t *p) {
    return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static inline void tb_hdr_encode(uint8_t out[TB_HDR_SIZE], const struct tb_hdr *h) {
    out[0] = h->version;
    out[1] = h->type;
    out[2] = (uint8_t) h->flags;
    out[3] = (uint8_t) (h->flags >> 8);
    tb_put32(out + 4, h->chan);
    tb_put32(out + 8, h->arg);
    tb_put32(out + 12, h->len);
}

static inline void tb_hdr_decode(struct tb_hdr *h, const uint8_t in[TB_HDR_SIZE]) {
    h->version = in[0];
    h->type = in[1];
    h->flags = (uint16_t) (in[2] | in[3] << 8);
    h->chan = tb_get32(in + 4);
    h->arg = tb_get32(in + 8);
    h->len = tb_get32(in + 12);
}

// A service or method name: 1..TB_MAX_NAME bytes of [A-Za-z0-9._-].
static inline bool tb_name_valid(const char *s, size_t n) {
    if (n == 0 || n > TB_MAX_NAME)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

// Splits "name NUL rest" at the first NUL. Returns the name length, or -1.
static inline int tb_split_name(const uint8_t *p, size_t len, size_t *rest_off) {
    const uint8_t *nul = memchr(p, 0, len < TB_MAX_NAME + 1 ? len : TB_MAX_NAME + 1);
    if (nul == NULL)
        return -1;
    size_t n = (size_t) (nul - p);
    if (!tb_name_valid((const char *) p, n))
        return -1;
    *rest_off = n + 1;
    return (int) n;
}

// Checks a header written by a guest. Returns 0 or a negative errno value.
static inline int tb_check_guest_hdr(const struct tb_hdr *h) {
    if (h->version != TB_VERSION)
        return -71; // EPROTO
    if (h->len > TB_MAX_PAYLOAD)
        return -90; // EMSGSIZE
    if (h->flags & ~TB_F_ALL)
        return -71;
    if (h->chan == 0)
        return -71;
    switch (h->type) {
        case TB_OPEN:
            if (h->flags & ~(TB_F_CALL | TB_F_BINARY))
                return -71;
            if (h->len < 4) // "s\0m\0" at least
                return -71;
            return 0;
        case TB_REQUEST:
            if (h->flags & ~TB_F_BINARY)
                return -71;
            if (h->arg == 0 || h->len < 2)
                return -71;
            return 0;
        case TB_DATA:
            if (h->flags & ~TB_F_EOF)
                return -71;
            if (h->len == 0 && !(h->flags & TB_F_EOF))
                return -71; // empty data says nothing and would cost a work item
            return 0;
        case TB_CREDIT:
            if (h->flags || h->len || h->arg == 0)
                return -71;
            return 0;
        case TB_CANCEL:
        case TB_CLOSE:
            if (h->flags || h->len)
                return -71;
            return 0;
        default:
            return -71;
    }
}

#ifndef TERMIOS_BUS_WIRE_ONLY

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

struct tb_frame {
    struct tb_hdr hdr;
    uint8_t *payload; // owned, NUL-terminated (len + 1 bytes)
};

struct tb_conn {
    int fd;
    uint32_t next_chan;
    // read buffer
    uint8_t buf[TB_HDR_SIZE + 4096];
    size_t have;
};

static inline int tb_open_path(struct tb_conn *c, const char *path) {
    c->fd = open(path, O_RDWR | O_CLOEXEC);
    if (c->fd < 0)
        return -errno;
    c->next_chan = 1;
    c->have = 0;
    return 0;
}

static inline int tb_open(struct tb_conn *c) {
    const char *path = getenv("TERMIOS_BUS");
    return tb_open_path(c, path && *path ? path : TB_DEVICE);
}

static inline void tb_close(struct tb_conn *c) {
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}

static inline uint32_t tb_new_chan(struct tb_conn *c) {
    uint32_t id = c->next_chan++;
    if (c->next_chan == 0)
        c->next_chan = 1;
    return id;
}

static inline int tb_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *) buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                poll(&pfd, 1, -1);
                continue;
            }
            return -errno;
        }
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

// Sends one frame. a and b are concatenated as the payload (either may be NULL).
static inline int tb_send2(struct tb_conn *c, uint8_t type, uint16_t flags, uint32_t chan,
        uint32_t arg, const void *a, size_t alen, const void *b, size_t blen) {
    if (alen + blen > TB_MAX_PAYLOAD)
        return -EMSGSIZE;
    uint8_t *frame = (uint8_t *) malloc(TB_HDR_SIZE + alen + blen);
    if (frame == NULL)
        return -ENOMEM;
    struct tb_hdr h = {TB_VERSION, type, flags, chan, arg, (uint32_t) (alen + blen)};
    tb_hdr_encode(frame, &h);
    if (alen)
        memcpy(frame + TB_HDR_SIZE, a, alen);
    if (blen)
        memcpy(frame + TB_HDR_SIZE + alen, b, blen);
    int err = tb_write_all(c->fd, frame, TB_HDR_SIZE + alen + blen);
    free(frame);
    return err;
}

static inline int tb_send(struct tb_conn *c, uint8_t type, uint16_t flags, uint32_t chan,
        uint32_t arg, const void *payload, size_t len) {
    return tb_send2(c, type, flags, chan, arg, payload, len, NULL, 0);
}

// Builds "service NUL method NUL" into out. Returns its length or -EINVAL.
static inline int tb_names(char *out, size_t cap, const char *service, const char *method) {
    size_t s = strlen(service), m = method ? strlen(method) : 0;
    if (!tb_name_valid(service, s) || (method && !tb_name_valid(method, m)) || s + m + 2 > cap)
        return -EINVAL;
    memcpy(out, service, s);
    out[s] = 0;
    if (!method)
        return (int) s + 1;
    memcpy(out + s + 1, method, m);
    out[s + 1 + m] = 0;
    return (int) (s + m + 2);
}

// Opens a channel (call when flags has TB_F_CALL). Returns the channel id.
static inline int64_t tb_open_chan(struct tb_conn *c, const char *service, const char *method,
        const void *params, size_t len, uint16_t flags, uint32_t timeout_ms) {
    char names[2 * (TB_MAX_NAME + 1)];
    int n = tb_names(names, sizeof(names), service, method);
    if (n < 0)
        return n;
    uint32_t chan = tb_new_chan(c);
    int err = tb_send2(c, TB_OPEN, flags, chan, timeout_ms, names, (size_t) n, params, len);
    if (err < 0)
        return err;
    return chan;
}

static inline int64_t tb_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static inline int tb_fill(struct tb_conn *c, size_t want, int64_t deadline_ms) {
    while (c->have < want) {
        if (deadline_ms >= 0) {
            int64_t left = deadline_ms - tb_now_ms();
            if (left <= 0)
                return -ETIMEDOUT;
            struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
            int r = poll(&pfd, 1, (int) (left > 1000000 ? 1000000 : left));
            if (r < 0) {
                if (errno == EINTR)
                    return -EINTR;
                return -errno;
            }
            if (r == 0)
                continue;
        }
        size_t room = sizeof(c->buf) - c->have;
        ssize_t n = read(c->fd, c->buf + c->have, room);
        if (n < 0) {
            if (errno == EAGAIN)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EPIPE;
        c->have += (size_t) n;
    }
    return 0;
}

// Reads one whole frame. deadline_ms is an absolute tb_now_ms() value or -1.
// Interrupted by a signal: -EINTR.
static inline int tb_recv(struct tb_conn *c, struct tb_frame *f, int64_t deadline_ms) {
    int err = tb_fill(c, TB_HDR_SIZE, deadline_ms);
    if (err < 0)
        return err;
    tb_hdr_decode(&f->hdr, c->buf);
    if (f->hdr.len > TB_MAX_PAYLOAD)
        return -EPROTO;
    f->payload = (uint8_t *) malloc(f->hdr.len + 1);
    if (f->payload == NULL)
        return -ENOMEM;
    memmove(c->buf, c->buf + TB_HDR_SIZE, c->have - TB_HDR_SIZE);
    c->have -= TB_HDR_SIZE;
    size_t got = 0;
    while (got < f->hdr.len) {
        if (c->have == 0) {
            err = tb_fill(c, 1, deadline_ms);
            if (err < 0) {
                // The header is consumed; the stream is now unusable.
                free(f->payload);
                f->payload = NULL;
                return err == -EINTR || err == -ETIMEDOUT ? -EPROTO : err;
            }
        }
        size_t take = c->have < f->hdr.len - got ? c->have : f->hdr.len - got;
        memcpy(f->payload + got, c->buf, take);
        memmove(c->buf, c->buf + take, c->have - take);
        c->have -= take;
        got += take;
    }
    f->payload[f->hdr.len] = 0;
    return 0;
}

static inline void tb_frame_free(struct tb_frame *f) {
    free(f->payload);
    f->payload = NULL;
}

// Extracts "errno":N from an error payload; returns 0 when absent.
static inline int tb_error_errno(const struct tb_frame *f) {
    const char *p = f->payload ? strstr((const char *) f->payload, "\"errno\":") : NULL;
    if (p == NULL)
        return 0;
    return atoi(p + 8);
}

// Synchronous call on a connection used by one thread. On success returns 0
// and the reply in *reply (caller frees reply->payload). A service error
// returns -errno from the error payload and leaves the payload in *reply.
static inline int tb_call(struct tb_conn *c, const char *service, const char *method,
        const void *params, size_t len, uint16_t flags, uint32_t timeout_ms,
        struct tb_frame *reply) {
    reply->payload = NULL;
    int64_t chan = tb_open_chan(c, service, method, params, len, flags | TB_F_CALL, timeout_ms);
    if (chan < 0)
        return (int) chan;
    // The kernel enforces timeout_ms; allow a short margin before giving up.
    int64_t deadline = timeout_ms ? tb_now_ms() + timeout_ms + 2000 : -1;
    for (;;) {
        struct tb_frame f;
        int err = tb_recv(c, &f, deadline);
        if (err == -ETIMEDOUT || err == -EINTR) {
            tb_send(c, TB_CANCEL, 0, (uint32_t) chan, 0, NULL, 0);
            return err;
        }
        if (err < 0)
            return err;
        if (f.hdr.chan != (uint32_t) chan || !(f.hdr.flags & TB_F_END)) {
            tb_frame_free(&f);
            continue;
        }
        *reply = f;
        if (f.hdr.type == TB_REPLY)
            return 0;
        int e = tb_error_errno(&f);
        return e > 0 ? -e : -EIO;
    }
}

#endif // TERMIOS_BUS_WIRE_ONLY
#endif
