// Drives kernel/hostbus.c through its device operations, as the syscall
// layer does, from host threads. Shared by unit.c and fuzz.c.
#ifndef HOSTBUS_HARNESS_H
#define HOSTBUS_HARNESS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/hostbus.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/poll.h"
#define TERMIOS_BUS_WIRE_ONLY
#include "tools/guest/termios-bus/termios_bus.h"

extern struct dev_ops hostbus_dev;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        exit(1); \
    } \
} while (0)

static inline struct fd *h_open(bool nonblock) {
    struct fd *fd = calloc(1, sizeof(*fd));
    fd->refcount = 1;
    fd->ops = &hostbus_dev.fd;
    fd->flags = O_RDWR_ | (nonblock ? O_NONBLOCK_ : 0);
    lock_init(&fd->lock);
    lock_init(&fd->poll_lock);
    list_init(&fd->poll_fds);
    int err = hostbus_dev.open(DYN_DEV_MAJOR, DEV_HOSTBUS_MINOR, fd);
    if (err < 0) {
        fprintf(stderr, "open failed %d\n", err);
        exit(1);
    }
    return fd;
}

static inline void h_close(struct fd *fd) {
    fd->ops->close(fd);
    free(fd);
}

static inline ssize_t h_write(struct fd *fd, const void *buf, size_t len) {
    return fd->ops->write(fd, buf, len);
}

static inline ssize_t h_frame(struct fd *fd, uint8_t type, uint16_t flags, uint32_t chan,
        uint32_t arg, const void *payload, size_t len) {
    uint8_t *buf = malloc(TB_HDR_SIZE + len);
    struct tb_hdr h = {TB_VERSION, type, flags, chan, arg, (uint32_t) len};
    tb_hdr_encode(buf, &h);
    if (len)
        memcpy(buf + TB_HDR_SIZE, payload, len);
    ssize_t r = h_write(fd, buf, TB_HDR_SIZE + len);
    free(buf);
    return r;
}

static inline ssize_t h_open_chan(struct fd *fd, uint32_t chan, bool call, const char *svc,
        const char *method, const char *params, uint32_t timeout_ms) {
    char buf[512];
    size_t s = strlen(svc), m = strlen(method), p = params ? strlen(params) : 0;
    memcpy(buf, svc, s + 1);
    memcpy(buf + s + 1, method, m + 1);
    if (p)
        memcpy(buf + s + m + 2, params, p);
    return h_frame(fd, TB_OPEN, call ? TB_F_CALL : 0, chan, timeout_ms, buf, s + m + 2 + p);
}

static inline uint64_t h_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

static inline void h_sleep_ms(unsigned ms) {
    struct timespec ts = {ms / 1000, (long) (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

struct h_frame {
    struct tb_hdr hdr;
    uint8_t payload[TB_MAX_PAYLOAD + 1];
};

// Reads exactly n bytes, retrying EAGAIN until timeout_ms. 0 on success.
static inline int h_read_exact(struct fd *fd, void *buf, size_t n, unsigned timeout_ms) {
    uint64_t deadline = h_now_ms() + timeout_ms;
    size_t got = 0;
    while (got < n) {
        ssize_t r = fd->ops->read(fd, (uint8_t *) buf + got, n - got);
        if (r == _EAGAIN) {
            if (h_now_ms() > deadline)
                return _ETIMEDOUT;
            h_sleep_ms(1);
            continue;
        }
        if (r < 0)
            return (int) r;
        if (r == 0)
            return -1; // end of file
        got += (size_t) r;
    }
    return 0;
}

// Reads one frame (nonblocking descriptors poll until timeout_ms).
static inline int h_recv(struct fd *fd, struct h_frame *f, unsigned timeout_ms) {
    uint8_t hdr[TB_HDR_SIZE];
    int err = h_read_exact(fd, hdr, TB_HDR_SIZE, timeout_ms);
    if (err)
        return err;
    tb_hdr_decode(&f->hdr, hdr);
    if (f->hdr.len > TB_MAX_PAYLOAD)
        return _EPROTO;
    err = h_read_exact(fd, f->payload, f->hdr.len, timeout_ms);
    f->payload[f->hdr.len] = 0;
    return err;
}

// Receives frames until one for chan with type (and arg when arg_match).
// Frames for other channels are skipped; CREDIT frames are counted.
static inline int h_expect(struct fd *fd, struct h_frame *f, uint32_t chan, uint8_t type,
        unsigned timeout_ms) {
    uint64_t deadline = h_now_ms() + timeout_ms;
    for (;;) {
        unsigned left = (unsigned) (deadline > h_now_ms() ? deadline - h_now_ms() : 0);
        int err = h_recv(fd, f, left);
        if (err)
            return err;
        if (f->hdr.chan == chan && f->hdr.type == type)
            return 0;
        if (f->hdr.chan == chan && (f->hdr.flags & TB_F_END) && type != TB_ERROR)
            return -1000 - f->hdr.type; // unexpected terminal frame
    }
}

#endif
