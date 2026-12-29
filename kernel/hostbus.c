// Host bus: kernel endpoint (/dev/termios-bus), bus thread, provider API.
// Design and guarantees: docs/HOST_BUS.md. Lock order: kernel/hostbus.h.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/hostbus.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/mm.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/dyndev.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "util/list.h"
#include "util/sync.h"
#define TERMIOS_BUS_WIRE_ONLY
#include "tools/guest/termios-bus/termios_bus.h"

#define HB_MAX_CHANNELS 64           // stream and event channels per connection
#define HB_MAX_SLOTS 64              // unanswered calls and requests
#define HB_MAX_ERRSLOTS 64           // unread errors for frames with no reply slot
#define HB_MAX_WORK 256              // queued or parked OPEN, REQUEST and DATA items
#define HB_QUEUE_LIMIT (4u << 20)    // DATA and EVENT bytes queued per connection
#define HB_MAX_WINDOW (1u << 20)     // credit cap per channel and direction
#define HB_MAX_SERVICES 64
// Bytes of every connection together: assembly buffers, work-item payloads,
// queued frames, and a fixed charge per connection. Past the budget, open
// fails with ENFILE and a guest frame that would need a new assembly buffer
// waits (EAGAIN with O_NONBLOCK). Provider frames and work items made from an
// already assembled frame are always charged, never refused, so a reply never
// fails for lack of budget; they are bounded per connection.
#define HB_BUS_BUDGET (8u << 20)
#define HB_CONN_CHARGE (16u << 10)
#define HB_BUDGET_WAIT_MS 10

enum { HB_ADMITTED = 0, HB_BLOCK = 1 };

enum hb_work_type {
    W_OPEN, W_REQUEST, W_DATA, W_CANCEL, W_CLOSE, W_WRITABLE, W_LIFECYCLE,
};

struct hb_conn;

struct hb_work {
    struct list link;
    enum hb_work_type type;
    struct hostbus_chan *chan;
    bool embedded;   // part of the channel; never freed, holds no reference
    bool counted;    // counts against the connection's HB_MAX_WORK
    bool decided;    // a deferred policy decision is attached
    int decision;
    uint64_t token;
    uint32_t id;
    int reason;
    bool eof;
    bool binary;
    struct hostbus_caller caller;
    char name[TB_MAX_NAME + 1]; // method of a REQUEST
    size_t len;
    size_t charge;   // bytes charged to the bus budget
    uint8_t *data; // follows the struct in the same allocation; NULL if embedded
};

// A queued host-to-guest frame.
struct hb_qframe {
    struct list link;
    struct tb_hdr hdr;
    bool slot;     // frees a reply slot when read
    bool errslot;  // frees an error slot when read
    bool chanslot; // frees a channel slot when read
    bool counted;  // payload counts against HB_QUEUE_LIMIT
    uint8_t payload[];
};

struct hb_req {
    struct list link;
    uint32_t id;
    bool binary;
};

struct hostbus_chan {
    int refs; // atomic
    struct hb_conn *conn;
    const struct hostbus_service *svc;
    const struct hostbus_method *method;
    uint32_t id;
    bool call;
    bool binary;
    bool lifecycle_sub;

    // Locked by conn->lock.
    bool in_table;
    bool done;          // terminal frame queued or connection gone
    bool close_queued;
    bool in_open;       // provider open callback running
    bool guest_eof, provider_eof;
    bool want_writable, writable_queued;
    uint32_t in_credit, out_credit, grant;
    int lc_event;
    unsigned lc_seq, lc_sent;
    struct list link;       // conn->chans
    struct list grant_link; // conn->grants
    struct list reqs;       // struct hb_req
    uint64_t bytes_in, bytes_out;

    // Locked by bus.lock.
    uint64_t deadline_ns;
    struct list timed_link;

    // Bus thread only.
    bool provider_open;
    bool deferred;
    uint64_t policy_token; // the decision that allowed the open (0: none asked)
    struct hb_work *deferred_work;
    struct list parked;

    void *data; // provider state
    struct hostbus_caller caller;
    char method_name[TB_MAX_NAME + 1];
    struct hb_work close_work;
    struct hb_work writable_work;
};

struct hb_conn {
    int refs; // atomic
    uint64_t id;
    lock_t lock;
    cond_t cond;
    struct fd *fd;  // NULL once the last descriptor closed
    int wakers;
    int sleepers;   // threads waiting in read or write; close waits for them
    int32_t frame_pid; // process that wrote the first byte of the frame being assembled
    unsigned n_work;   // queued and parked work items from guest frames
    bool dead, broken;
    struct list chans;
    struct list out;
    struct list grants;
    struct list conn_link;

    // Read cursor.
    bool cur_valid;
    uint8_t cur_hdr[TB_HDR_SIZE];
    const uint8_t *cur_payload;
    size_t cur_len, cur_off;
    struct hb_qframe *cur_frame;
    uint8_t synth[96];

    // Write assembly.
    uint8_t ahdr[TB_HDR_SIZE];
    size_t ahave;
    struct tb_hdr h;
    uint8_t *apay;
    size_t apay_have;
    size_t apay_charge; // bytes of apay charged to the bus budget
    bool held, held_blocked;

    unsigned n_channels, n_slots, n_errslots;
    size_t queued, high_water;
    bool limit_blocked;
};

static struct {
    pthread_once_t once;
    lock_t lock; // work, timed, deferred, policy, audit, thread start
    cond_t cond;
    struct list work;
    struct list timed;
    struct list deferred;
    bool thread_started;
    pthread_t thread;
    uint64_t next_token;
    hostbus_policy_fn policy;
    void *policy_ctx;
    hostbus_audit_fn audit;
    void *audit_ctx;

    lock_t conns_lock;
    struct list conns;
    int lc_event;
    unsigned lc_seq;

    lock_t reg_lock;
    const struct hostbus_service *services[HB_MAX_SERVICES];
    size_t n_services; // atomic, release on publish
    int dev_err;
} bus = {.once = PTHREAD_ONCE_INIT};

static void bus_setup(void) {
    lock_init(&bus.lock);
    cond_init(&bus.cond);
    list_init(&bus.work);
    list_init(&bus.timed);
    list_init(&bus.deferred);
    lock_init(&bus.conns_lock);
    list_init(&bus.conns);
    lock_init(&bus.reg_lock);
    bus.next_token = 1;
}

static void bus_ensure(void) {
    pthread_once(&bus.once, bus_setup);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

// ---- the bus-wide byte budget ----

static size_t budget_limit = HB_BUS_BUDGET;
static size_t budget_used;

static void budget_add(size_t bytes) {
    __atomic_add_fetch(&budget_used, bytes, __ATOMIC_RELAXED);
}

static void budget_sub(size_t bytes) {
    __atomic_sub_fetch(&budget_used, bytes, __ATOMIC_RELAXED);
}

static bool budget_room(size_t bytes) {
    return __atomic_load_n(&budget_used, __ATOMIC_RELAXED) + bytes <=
        __atomic_load_n(&budget_limit, __ATOMIC_RELAXED);
}

size_t hostbus_bytes_in_use(void) {
    return __atomic_load_n(&budget_used, __ATOMIC_RELAXED);
}

void hostbus_set_budget(size_t bytes) {
    __atomic_store_n(&budget_limit, bytes ? bytes : HB_BUS_BUDGET, __ATOMIC_RELAXED);
}

// ---- references ----

static void conn_retain(struct hb_conn *conn) {
    __atomic_add_fetch(&conn->refs, 1, __ATOMIC_RELAXED);
}

static void qframe_free(struct hb_qframe *f) {
    if (f == NULL)
        return;
    budget_sub(f->hdr.len);
    free(f);
}

static void conn_release(struct hb_conn *conn) {
    if (__atomic_sub_fetch(&conn->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    struct hb_qframe *f, *tmp;
    list_for_each_entry_safe(&conn->out, f, tmp, link) {
        list_remove(&f->link);
        qframe_free(f);
    }
    qframe_free(conn->cur_frame);
    if (conn->apay != NULL)
        budget_sub(conn->apay_charge);
    free(conn->apay);
    cond_destroy(&conn->cond);
    free(conn);
    budget_sub(HB_CONN_CHARGE);
}

void hostbus_chan_retain(struct hostbus_chan *chan) {
    __atomic_add_fetch(&chan->refs, 1, __ATOMIC_RELAXED);
}

void hostbus_chan_release(struct hostbus_chan *chan) {
    if (__atomic_sub_fetch(&chan->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    struct hb_req *r, *tmp;
    list_for_each_entry_safe(&chan->reqs, r, tmp, link) {
        list_remove(&r->link);
        free(r);
    }
    struct hb_conn *conn = chan->conn;
    free(chan);
    conn_release(conn);
}

void hostbus_chan_set_data(struct hostbus_chan *chan, void *data) { chan->data = data; }
void *hostbus_chan_data(struct hostbus_chan *chan) { return chan->data; }
const struct hostbus_caller *hostbus_chan_caller(struct hostbus_chan *chan) { return &chan->caller; }
const char *hostbus_chan_method(struct hostbus_chan *chan) { return chan->method_name; }
uint64_t hostbus_chan_policy_token(struct hostbus_chan *chan) { return chan->policy_token; }

// ---- work queue ----

static struct hb_work *work_new(enum hb_work_type type, struct hostbus_chan *chan, size_t len) {
    struct hb_work *w = calloc(1, sizeof(*w) + len);
    if (w == NULL)
        return NULL;
    w->type = type;
    w->chan = chan;
    w->len = len;
    w->data = (uint8_t *) (w + 1);
    w->decision = -1;
    w->charge = len;
    budget_add(len);
    if (chan)
        hostbus_chan_retain(chan);
    return w;
}

static void conn_wake(struct hb_conn *conn, int events);

static void work_free(struct hb_work *w) {
    if (w->embedded)
        return;
    if (w->counted) {
        struct hb_conn *conn = w->chan->conn;
        lock(&conn->lock);
        bool was_full = conn->n_work-- >= HB_MAX_WORK;
        if (was_full)
            notify(&conn->cond);
        unlock(&conn->lock);
        if (was_full)
            conn_wake(conn, POLL_WRITE);
    }
    if (w->chan)
        hostbus_chan_release(w->chan);
    budget_sub(w->charge);
    free(w);
}

static void work_queue(struct hb_work *w) {
    lock(&bus.lock);
    list_add_tail(&bus.work, &w->link);
    notify(&bus.cond);
    unlock(&bus.lock);
}

// ---- JSON helpers ----

static size_t json_escape(char *out, size_t cap, const char *s) {
    size_t n = 0;
    for (; s && *s && n + 7 < cap; s++) {
        unsigned char c = (unsigned char) *s;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char) c;
        } else if (c < 0x20) {
            n += (size_t) snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char) c;
        }
    }
    out[n] = 0;
    return n;
}

static int error_json(char *out, size_t cap, int linux_errno, const char *code, const char *message) {
    char esc_code[64], esc_msg[256];
    json_escape(esc_code, sizeof(esc_code), code ? code : "error");
    json_escape(esc_msg, sizeof(esc_msg), message ? message : "");
    int n = snprintf(out, cap, "{\"code\":\"%s\",\"errno\":%d,\"message\":\"%s\"}",
            esc_code, linux_errno, esc_msg);
    return n < 0 ? 0 : (n >= (int) cap ? (int) cap - 1 : n);
}

// ---- host-to-guest queue (conn->lock held) ----

static struct hb_qframe *qframe_new(uint8_t type, uint16_t flags, uint32_t chan, uint32_t arg,
        const void *payload, size_t len) {
    struct hb_qframe *f = malloc(sizeof(*f) + len);
    if (f == NULL)
        return NULL;
    budget_add(len);
    f->hdr = (struct tb_hdr) {TB_VERSION, type, flags, chan, arg, (uint32_t) len};
    f->slot = f->errslot = f->chanslot = f->counted = false;
    if (len)
        memcpy(f->payload, payload, len);
    return f;
}

static void conn_break(struct hb_conn *conn, int reason);

// Queues a frame. Allocation failure breaks the connection: the reserved
// slot cannot be honoured, so the guest sees end of file instead of a hang.
static bool conn_push(struct hb_conn *conn, uint8_t type, uint16_t flags, uint32_t chan,
        uint32_t arg, const void *payload, size_t len, bool slot, bool chanslot, bool counted) {
    struct hb_qframe *f = qframe_new(type, flags, chan, arg, payload, len);
    if (f == NULL) {
        conn_break(conn, HOSTBUS_CLOSE_PROTOCOL);
        return false;
    }
    f->slot = slot;
    f->chanslot = chanslot;
    f->counted = counted;
    if (counted) {
        conn->queued += len;
        if (conn->queued > conn->high_water)
            conn->high_water = conn->queued;
    }
    list_add_tail(&conn->out, &f->link);
    notify(&conn->cond);
    return true;
}

static void push_error(struct hb_conn *conn, uint32_t chan, uint32_t arg, int linux_errno,
        const char *code, const char *message, bool slot, bool chanslot) {
    char buf[384];
    int n = error_json(buf, sizeof(buf), linux_errno, code, message);
    conn_push(conn, TB_ERROR, TB_F_END, chan, arg, buf, (size_t) n, slot, chanslot, false);
}

// Wakes pollers of the connection's descriptor from a non-guest thread.
static void conn_wake(struct hb_conn *conn, int events) {
    lock(&conn->lock);
    struct fd *fd = conn->fd;
    if (fd)
        conn->wakers++;
    notify(&conn->cond);
    unlock(&conn->lock);
    if (fd == NULL)
        return;
    poll_wakeup(fd, events);
    lock(&conn->lock);
    if (--conn->wakers == 0)
        notify(&conn->cond);
    unlock(&conn->lock);
}

static void schedule_writable(struct hostbus_chan *chan) {
    if (chan->done || chan->writable_queued)
        return;
    chan->want_writable = false;
    chan->writable_queued = true;
    work_queue(&chan->writable_work);
}

static void grant_list_add(struct hb_conn *conn, struct hostbus_chan *chan) {
    if (list_null(&chan->grant_link))
        list_add_tail(&conn->grants, &chan->grant_link);
    notify(&conn->cond);
}

static void grant_credit(struct hostbus_chan *chan, size_t bytes) {
    if (chan->done || bytes == 0)
        return;
    uint64_t in = (uint64_t) chan->in_credit + bytes;
    uint64_t g = (uint64_t) chan->grant + bytes;
    chan->in_credit = in > HB_MAX_WINDOW ? HB_MAX_WINDOW : (uint32_t) in;
    chan->grant = g > HB_MAX_WINDOW ? HB_MAX_WINDOW : (uint32_t) g;
    grant_list_add(chan->conn, chan);
}

// Ends a channel (conn->lock held): it leaves the table, pending requests are
// answered when frames are wanted, and the provider's close is queued once.
static void chan_end(struct hostbus_chan *chan, int reason, bool frames) {
    struct hb_conn *conn = chan->conn;
    if (chan->done)
        return;
    chan->done = true;
    if (chan->in_table) {
        list_remove(&chan->link);
        chan->in_table = false;
    }
    list_remove_safe(&chan->grant_link);
    struct hb_req *r, *tmp;
    list_for_each_entry_safe(&chan->reqs, r, tmp, link) {
        if (frames)
            push_error(conn, chan->id, r->id, -_ENOTCONN, "closed", "channel ended", true, false);
        else if (conn->n_slots > 0)
            conn->n_slots--;
        list_remove(&r->link);
        free(r);
    }
    if (!frames) {
        // No terminal frame will be read: release what it would have freed.
        if (chan->call) {
            if (conn->n_slots > 0)
                conn->n_slots--;
        } else if (conn->n_channels > 0) {
            conn->n_channels--;
        }
    }
    lock(&bus.lock);
    list_remove_safe(&chan->timed_link);
    unlock(&bus.lock);
    if (!chan->close_queued) {
        chan->close_queued = true;
        chan->close_work.reason = reason;
        work_queue(&chan->close_work);
    }
}

// Ends a channel with a terminal frame that releases the channel's slot.
static void chan_end_with(struct hostbus_chan *chan, uint8_t type, uint32_t arg,
        const void *payload, size_t len, int reason) {
    if (chan->done)
        return;
    uint16_t flags = TB_F_END;
    if (type == TB_REPLY && chan->binary)
        flags |= TB_F_BINARY;
    conn_push(chan->conn, type, flags, chan->id, arg, payload, len, chan->call, !chan->call, false);
    chan_end(chan, reason, true);
}

static void chan_end_error(struct hostbus_chan *chan, int linux_errno, const char *code,
        const char *message, int reason) {
    char buf[384];
    int n = error_json(buf, sizeof(buf), linux_errno, code, message);
    chan_end_with(chan, TB_ERROR, 0, buf, (size_t) n, reason);
}

static void conn_break(struct hb_conn *conn, int reason) {
    if (conn->broken)
        return;
    conn->broken = true;
    struct hostbus_chan *chan, *tmp;
    list_for_each_entry_safe(&conn->chans, chan, tmp, link)
        chan_end(chan, reason, false);
    notify(&conn->cond);
}

// ---- service registry ----

static const struct hostbus_service *find_service(const char *name, size_t len) {
    size_t n = __atomic_load_n(&bus.n_services, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        const struct hostbus_service *s = bus.services[i];
        if (strlen(s->name) == len && memcmp(s->name, name, len) == 0)
            return s;
    }
    return NULL;
}

static const struct hostbus_method *find_method(const struct hostbus_service *s,
        const char *name, size_t len) {
    for (size_t i = 0; i < s->n_methods; i++) {
        if (strlen(s->methods[i].name) == len && memcmp(s->methods[i].name, name, len) == 0)
            return &s->methods[i];
    }
    return NULL;
}

int hostbus_register(const struct hostbus_service *service) {
    bus_ensure();
    if (service == NULL || service->name == NULL || service->ops == NULL ||
            !tb_name_valid(service->name, strlen(service->name)))
        return -EINVAL;
    for (size_t i = 0; i < service->n_methods; i++) {
        const char *m = service->methods[i].name;
        if (m == NULL || !tb_name_valid(m, strlen(m)))
            return -EINVAL;
    }
    lock(&bus.reg_lock);
    int err = 0;
    if (find_service(service->name, strlen(service->name)))
        err = -EEXIST;
    else if (bus.n_services >= HB_MAX_SERVICES)
        err = -ENOSPC;
    else {
        bus.services[bus.n_services] = service;
        __atomic_store_n(&bus.n_services, bus.n_services + 1, __ATOMIC_RELEASE);
    }
    unlock(&bus.reg_lock);
    return err;
}

// ---- guest credentials ----

static void capture_caller(struct hostbus_caller *c) {
    memset(c, 0, sizeof(*c));
    c->pid = -1;
    if (current == NULL)
        return;
    c->pid = current->tgid;
    c->uid = current->euid;
    c->gid = current->egid;
    char *path = malloc(MAX_PATH + 1);
    if (path == NULL)
        return;
    lock(&current->general_lock);
    if (current->mm != NULL && current->mm->exefile != NULL &&
            generic_getpath(current->mm->exefile, path) == 0)
        snprintf(c->exe, sizeof(c->exe), "%s", path);
    unlock(&current->general_lock);
    free(path);
}

// ---- guest frame admission (conn->lock held) ----

static struct hostbus_chan *find_chan(struct hb_conn *conn, uint32_t id) {
    struct hostbus_chan *chan;
    list_for_each_entry(&conn->chans, chan, link) {
        if (chan->id == id)
            return chan;
    }
    return NULL;
}

static struct hb_req *find_req(struct hostbus_chan *chan, uint32_t id) {
    struct hb_req *r;
    list_for_each_entry(&chan->reqs, r, link) {
        if (r->id == id)
            return r;
    }
    return NULL;
}

// Reports an error for a frame that holds no reply slot. The error reserve
// is separate from reply slots, so it is exhausted only by a guest that never
// reads; then the frame waits (HB_BLOCK).
static int immediate_error(struct hb_conn *conn, uint32_t chan, uint32_t arg, int linux_errno,
        const char *code, const char *message) {
    if (conn->n_errslots >= HB_MAX_ERRSLOTS)
        return HB_BLOCK;
    char buf[384];
    int n = error_json(buf, sizeof(buf), linux_errno, code, message);
    struct hb_qframe *f = qframe_new(TB_ERROR, TB_F_END, chan, arg, buf, (size_t) n);
    if (f == NULL)
        return _ENOMEM;
    f->errslot = true;
    conn->n_errslots++;
    list_add_tail(&conn->out, &f->link);
    notify(&conn->cond);
    return HB_ADMITTED;
}

// Calls and requests take a reply slot when admitted.
static bool needs_slot(const struct tb_hdr *h) {
    return (h->type == TB_OPEN && (h->flags & TB_F_CALL)) || h->type == TB_REQUEST;
}

// OPEN, REQUEST and DATA queue a work item; their number is bounded.
static bool counts_work(const struct tb_hdr *h) {
    return h->type == TB_OPEN || h->type == TB_REQUEST || h->type == TB_DATA;
}

static bool frame_would_block(struct hb_conn *conn) {
    return (needs_slot(&conn->h) && conn->n_slots >= HB_MAX_SLOTS) ||
        (counts_work(&conn->h) && conn->n_work >= HB_MAX_WORK);
}

static bool conn_writable(struct hb_conn *conn) {
    return !conn->broken && !conn->held_blocked && conn->n_slots < HB_MAX_SLOTS &&
        conn->n_errslots < HB_MAX_ERRSLOTS && conn->n_work < HB_MAX_WORK;
}

static int admit_open(struct hb_conn *conn, const struct hostbus_caller *caller) {
    const struct tb_hdr *h = &conn->h;
    const uint8_t *p = conn->apay;
    if (find_chan(conn, h->chan))
        return _EPROTO;
    size_t off1, off2;
    int slen = tb_split_name(p, h->len, &off1);
    if (slen < 0)
        return _EPROTO;
    int mlen = tb_split_name(p + off1, h->len - off1, &off2);
    if (mlen < 0)
        return _EPROTO;
    const uint8_t *params = p + off1 + off2;
    size_t plen = h->len - off1 - off2;
    bool call = h->flags & TB_F_CALL;

    const struct hostbus_service *svc = find_service((const char *) p, (size_t) slen);
    const struct hostbus_method *m = svc ? find_method(svc, (const char *) p + off1, (size_t) mlen) : NULL;
    if (m == NULL)
        return immediate_error(conn, h->chan, 0, -_ENOENT, "no-service", "unknown service or method");
    if (call != (m->kind == HOSTBUS_CALL))
        return immediate_error(conn, h->chan, 0, -_EINVAL, "no-service",
                call ? "method is not a call" : "method is a call");
    if (call) {
        if (conn->n_slots >= HB_MAX_SLOTS)
            return HB_BLOCK;
    } else if (conn->n_channels >= HB_MAX_CHANNELS) {
        return immediate_error(conn, h->chan, 0, -_EMFILE, "busy", "channel limit reached");
    }

    struct hostbus_chan *chan = calloc(1, sizeof(*chan));
    struct hb_work *w = chan ? calloc(1, sizeof(*w) + plen) : NULL;
    if (w == NULL) {
        free(chan);
        return immediate_error(conn, h->chan, 0, -_ENOMEM, "busy", "out of memory");
    }
    w->charge = plen;
    budget_add(plen);
    chan->refs = 1; // released after the close work item runs
    chan->conn = conn;
    conn_retain(conn);
    chan->svc = svc;
    chan->method = m;
    chan->id = h->chan;
    chan->call = call;
    chan->binary = h->flags & TB_F_BINARY;
    chan->in_credit = TB_WINDOW;
    chan->out_credit = TB_WINDOW;
    chan->caller = *caller;
    memcpy(chan->method_name, p + off1, (size_t) mlen);
    chan->method_name[mlen] = 0;
    list_init(&chan->reqs);
    list_init(&chan->parked);
    chan->grant_link.next = chan->grant_link.prev = NULL;
    chan->timed_link.next = chan->timed_link.prev = NULL;
    chan->close_work = (struct hb_work) {.type = W_CLOSE, .chan = chan, .embedded = true, .decision = -1};
    chan->writable_work = (struct hb_work) {.type = W_WRITABLE, .chan = chan, .embedded = true, .decision = -1};
    if (svc->flags & HOSTBUS_SVC_TRUSTED && strcmp(chan->method_name, "lifecycle") == 0) {
        chan->lifecycle_sub = true;
        // conns_lock is outside conn->lock: read the sequence atomically.
        chan->lc_seq = chan->lc_sent = __atomic_load_n(&bus.lc_seq, __ATOMIC_ACQUIRE);
    }
    list_add_tail(&conn->chans, &chan->link);
    chan->in_table = true;
    if (call)
        conn->n_slots++;
    else
        conn->n_channels++;

    if (call && h->arg) {
        chan->deadline_ns = now_ns() + (uint64_t) h->arg * 1000000ull;
        lock(&bus.lock);
        list_add_tail(&bus.timed, &chan->timed_link);
        notify(&bus.cond);
        unlock(&bus.lock);
    }

    w->type = W_OPEN;
    w->counted = true;
    conn->n_work++;
    w->data = (uint8_t *) (w + 1);
    w->chan = chan;
    hostbus_chan_retain(chan);
    w->decision = -1;
    w->caller = *caller;
    w->binary = chan->binary;
    w->len = plen;
    if (plen)
        memcpy(w->data, params, plen);
    work_queue(w);
    return HB_ADMITTED;
}

static int admit_request(struct hb_conn *conn, const struct hostbus_caller *caller) {
    const struct tb_hdr *h = &conn->h;
    size_t off;
    int mlen = tb_split_name(conn->apay, h->len, &off);
    if (mlen < 0)
        return _EPROTO;
    struct hostbus_chan *chan = find_chan(conn, h->chan);
    if (chan == NULL)
        return immediate_error(conn, h->chan, h->arg, -_ENOTCONN, "closed", "no such channel");
    if (chan->call || chan->method->kind != HOSTBUS_STREAM)
        return immediate_error(conn, h->chan, h->arg, -_EINVAL, "no-service", "requests need a stream channel");
    if (find_req(chan, h->arg))
        return _EPROTO;
    if (conn->n_slots >= HB_MAX_SLOTS)
        return HB_BLOCK;
    struct hb_req *r = calloc(1, sizeof(*r));
    struct hb_work *w = r ? work_new(W_REQUEST, chan, h->len - off) : NULL;
    if (w == NULL) {
        free(r);
        return immediate_error(conn, h->chan, h->arg, -_ENOMEM, "busy", "out of memory");
    }
    r->id = h->arg;
    r->binary = h->flags & TB_F_BINARY;
    list_add_tail(&chan->reqs, &r->link);
    conn->n_slots++;
    w->counted = true;
    conn->n_work++;
    w->id = h->arg;
    w->caller = *caller;
    w->binary = r->binary;
    memcpy(w->name, conn->apay, (size_t) mlen);
    w->name[mlen] = 0;
    if (w->len)
        memcpy(w->data, conn->apay + off, w->len);
    work_queue(w);
    return HB_ADMITTED;
}

static int admit_data(struct hb_conn *conn) {
    const struct tb_hdr *h = &conn->h;
    struct hostbus_chan *chan = find_chan(conn, h->chan);
    if (chan == NULL)
        return HB_ADMITTED; // ended meanwhile; the guest reads its terminal frame
    if (chan->call || chan->guest_eof || h->len > chan->in_credit)
        return _EPROTO;
    if (chan->method->kind != HOSTBUS_STREAM)
        return _EPROTO;
    struct hb_work *w = work_new(W_DATA, chan, h->len);
    if (w == NULL)
        return _ENOMEM;
    w->counted = true;
    conn->n_work++;
    chan->in_credit -= h->len;
    chan->bytes_in += h->len;
    if (h->flags & TB_F_EOF)
        chan->guest_eof = true;
    w->eof = h->flags & TB_F_EOF;
    if (h->len)
        memcpy(w->data, conn->apay, h->len);
    work_queue(w);
    return HB_ADMITTED;
}

static int admit_cancel(struct hb_conn *conn, bool close) {
    const struct tb_hdr *h = &conn->h;
    struct hostbus_chan *chan = find_chan(conn, h->chan);
    if (chan == NULL)
        return HB_ADMITTED;
    if (!close && h->arg != 0) {
        struct hb_req *r = find_req(chan, h->arg);
        if (r == NULL)
            return HB_ADMITTED;
        struct hb_work *w = work_new(W_CANCEL, chan, 0);
        if (w == NULL)
            return _ENOMEM;
        w->id = r->id;
        list_remove(&r->link);
        free(r);
        push_error(conn, chan->id, h->arg, -_ECANCELED, "canceled", "canceled by the guest", true, false);
        work_queue(w);
        return HB_ADMITTED;
    }
    if (chan->call) {
        struct hb_work *w = work_new(W_CANCEL, chan, 0);
        if (w == NULL)
            return _ENOMEM;
        work_queue(w);
        chan_end_error(chan, -_ECANCELED, "canceled", "canceled by the guest", HOSTBUS_CLOSE_GUEST);
        return HB_ADMITTED;
    }
    chan_end_with(chan, TB_CLOSE, 0, NULL, 0, HOSTBUS_CLOSE_GUEST);
    return HB_ADMITTED;
}

static int admit_credit(struct hb_conn *conn) {
    struct hostbus_chan *chan = find_chan(conn, conn->h.chan);
    if (chan == NULL)
        return HB_ADMITTED;
    uint64_t c = (uint64_t) chan->out_credit + conn->h.arg;
    chan->out_credit = c > HB_MAX_WINDOW ? HB_MAX_WINDOW : (uint32_t) c;
    if (chan->want_writable)
        schedule_writable(chan);
    return HB_ADMITTED;
}

static int admit(struct hb_conn *conn, const struct hostbus_caller *caller) {
    if (counts_work(&conn->h) && conn->n_work >= HB_MAX_WORK)
        return HB_BLOCK;
    switch (conn->h.type) {
        case TB_OPEN: return admit_open(conn, caller);
        case TB_REQUEST: return admit_request(conn, caller);
        case TB_DATA: return admit_data(conn);
        case TB_CREDIT: return admit_credit(conn);
        case TB_CANCEL: return admit_cancel(conn, false);
        case TB_CLOSE: return admit_cancel(conn, true);
        default: return _EPROTO;
    }
}

static bool frame_needs_caller(const struct tb_hdr *h) {
    return h->type == TB_OPEN || h->type == TB_REQUEST;
}

// ---- device operations (guest threads) ----

// Waits on the connection (conn->lock held). After the descriptor is closed
// the sleeper leaves with _EBADF and must not touch the descriptor again:
// hb_close waits for every sleeper to leave before the descriptor is freed.
static int conn_sleep_timed(struct hb_conn *conn, struct timespec *timeout) {
    conn->sleepers++;
    int e = wait_for(&conn->cond, &conn->lock, timeout);
    conn->sleepers--;
    if (conn->dead) {
        notify(&conn->cond);
        return _EBADF;
    }
    return e == _ETIMEDOUT ? 0 : e;
}

static int conn_sleep(struct hb_conn *conn) {
    return conn_sleep_timed(conn, NULL);
}

static void bus_thread_start(void);

static int hb_open(int major, int minor, struct fd *fd) {
    (void) major;
    (void) minor;
    bus_ensure();
    if (!budget_room(HB_CONN_CHARGE))
        return _ENFILE;
    struct hb_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL)
        return _ENOMEM;
    conn->refs = 1;
    static uint64_t next_conn_id;
    conn->id = __atomic_add_fetch(&next_conn_id, 1, __ATOMIC_RELAXED);
    lock_init(&conn->lock);
    cond_init(&conn->cond);
    list_init(&conn->chans);
    list_init(&conn->out);
    list_init(&conn->grants);
    conn->fd = fd;
    bus_thread_start();
    lock(&bus.lock);
    bool ok = bus.thread_started;
    unlock(&bus.lock);
    if (!ok) {
        cond_destroy(&conn->cond);
        free(conn);
        return _ENOMEM;
    }
    budget_add(HB_CONN_CHARGE);
    lock(&bus.conns_lock);
    list_add_tail(&bus.conns, &conn->conn_link);
    unlock(&bus.conns_lock);
    fd->data = conn;
    return 0;
}

static int hb_close(struct fd *fd) {
    struct hb_conn *conn = fd->data;
    if (conn == NULL)
        return 0;
    lock(&bus.conns_lock);
    list_remove(&conn->conn_link);
    unlock(&bus.conns_lock);
    lock(&conn->lock);
    conn->fd = NULL;
    conn->dead = true;
    notify(&conn->cond);
    while (conn->wakers > 0 || conn->sleepers > 0)
        wait_for_ignore_signals(&conn->cond, &conn->lock, NULL);
    struct hostbus_chan *chan, *tmp;
    list_for_each_entry_safe(&conn->chans, chan, tmp, link)
        chan_end(chan, HOSTBUS_CLOSE_PEER_GONE, false);
    unlock(&conn->lock);
    fd->data = NULL;
    conn_release(conn);
    return 0;
}

// Picks the next frame to read (conn->lock held). Returns false when none.
static bool next_frame(struct hb_conn *conn, bool *freed) {
    if (!list_empty(&conn->grants)) {
        struct hostbus_chan *chan = list_first_entry(&conn->grants, struct hostbus_chan, grant_link);
        struct tb_hdr h;
        size_t len = 0;
        if (chan->grant > 0) {
            h = (struct tb_hdr) {TB_VERSION, TB_CREDIT, 0, chan->id, chan->grant, 0};
            chan->grant = 0;
        } else {
            len = (size_t) snprintf((char *) conn->synth, sizeof(conn->synth),
                    "{\"event\":\"%s\",\"seq\":%u}",
                    chan->lc_event == HOSTBUS_SUSPEND ? "suspend" : "resume", chan->lc_seq);
            h = (struct tb_hdr) {TB_VERSION, TB_EVENT, 0, chan->id, 0, (uint32_t) len};
            chan->lc_sent = chan->lc_seq;
        }
        if (chan->grant == 0 && chan->lc_sent == chan->lc_seq)
            list_remove(&chan->grant_link);
        tb_hdr_encode(conn->cur_hdr, &h);
        conn->cur_payload = conn->synth;
        conn->cur_len = TB_HDR_SIZE + len;
        conn->cur_off = 0;
        conn->cur_frame = NULL;
        conn->cur_valid = true;
        return true;
    }
    if (list_empty(&conn->out))
        return false;
    struct hb_qframe *f = list_first_entry(&conn->out, struct hb_qframe, link);
    list_remove(&f->link);
    if (f->slot && conn->n_slots > 0) {
        conn->n_slots--;
        *freed = true;
    }
    if (f->errslot && conn->n_errslots > 0) {
        conn->n_errslots--;
        *freed = true;
    }
    if (f->chanslot && conn->n_channels > 0) {
        conn->n_channels--;
        *freed = true;
    }
    if (f->counted)
        conn->queued -= f->hdr.len;
    tb_hdr_encode(conn->cur_hdr, &f->hdr);
    conn->cur_payload = f->payload;
    conn->cur_len = TB_HDR_SIZE + f->hdr.len;
    conn->cur_off = 0;
    conn->cur_frame = f;
    conn->cur_valid = true;
    return true;
}

static ssize_t hb_read(struct fd *fd, void *buf, size_t size) {
    struct hb_conn *conn = fd->data;
    if (conn == NULL)
        return _EBADF;
    if (size == 0)
        return 0;
    bool nonblock = fd->flags & O_NONBLOCK_;
    uint8_t *out = buf;
    size_t done = 0;
    ssize_t err = 0;
    bool freed = false, gone = false;
    conn_retain(conn);
    lock(&conn->lock);
    while (done < size) {
        if (conn->dead) {
            gone = true;
            err = _EBADF;
            break;
        }
        if (!conn->cur_valid && !next_frame(conn, &freed)) {
            if (done > 0 || conn->broken)
                break;
            if (nonblock) {
                err = _EAGAIN;
                break;
            }
            int e = conn_sleep(conn);
            if (e == _EBADF)
                gone = true;
            if (e < 0) {
                err = e;
                break;
            }
            continue;
        }
        while (done < size && conn->cur_off < conn->cur_len) {
            size_t off = conn->cur_off;
            if (off < TB_HDR_SIZE) {
                size_t n = TB_HDR_SIZE - off;
                if (n > size - done)
                    n = size - done;
                memcpy(out + done, conn->cur_hdr + off, n);
                done += n;
                conn->cur_off += n;
            } else {
                size_t n = conn->cur_len - off;
                if (n > size - done)
                    n = size - done;
                memcpy(out + done, conn->cur_payload + (off - TB_HDR_SIZE), n);
                done += n;
                conn->cur_off += n;
            }
        }
        if (conn->cur_off == conn->cur_len) {
            qframe_free(conn->cur_frame);
            conn->cur_frame = NULL;
            conn->cur_valid = false;
        }
    }
    if (freed) {
        conn->held_blocked = false;
        notify(&conn->cond);
    }
    if (conn->limit_blocked && conn->queued < HB_QUEUE_LIMIT) {
        conn->limit_blocked = false;
        struct hostbus_chan *chan;
        list_for_each_entry(&conn->chans, chan, link) {
            if (chan->want_writable)
                schedule_writable(chan);
        }
    }
    unlock(&conn->lock);
    if (freed && !gone)
        poll_wakeup(fd, POLL_WRITE);
    conn_release(conn);
    if (done > 0)
        return (ssize_t) done;
    return err;
}

static int32_t writer_pid(void) {
    return current != NULL ? current->tgid : -1;
}

static void drop_assembly(struct hb_conn *conn) {
    if (conn->apay != NULL)
        budget_sub(conn->apay_charge);
    free(conn->apay);
    conn->apay = NULL;
    conn->held = conn->held_blocked = false;
    conn->ahave = conn->apay_have = 0;
}

static ssize_t hb_write(struct fd *fd, const void *buf, size_t size) {
    struct hb_conn *conn = fd->data;
    if (conn == NULL)
        return _EBADF;
    bool nonblock = fd->flags & O_NONBLOCK_;
    const uint8_t *in = buf;
    size_t consumed = 0;
    size_t frame_begin = 0; // bytes of this write before the current frame
    bool frame_here = false; // the current frame began in this write
    ssize_t ret = 0;
    bool gone = false;
    int32_t me = writer_pid();
    struct hostbus_caller caller = {.pid = -1};
    bool have_caller = false;
    conn_retain(conn);
    lock(&conn->lock);
    for (;;) {
        if (conn->dead) {
            gone = true;
            ret = consumed ? (ssize_t) consumed : _EBADF;
            break;
        }
        if (conn->broken) {
            ret = consumed ? (ssize_t) consumed : _EPROTO;
            break;
        }
        // The process that wrote a frame's first byte must write the rest:
        // the policy names it, so nobody else may complete its frame.
        if ((conn->ahave > 0 || conn->held) && !frame_here && conn->frame_pid != me) {
            conn_break(conn, HOSTBUS_CLOSE_PROTOCOL);
            ret = consumed ? (ssize_t) consumed : _EPROTO;
            break;
        }
        if (conn->held) {
            if (!have_caller && frame_needs_caller(&conn->h)) {
                // Reading the executable path may touch the filesystem; do
                // it without the connection lock.
                unlock(&conn->lock);
                capture_caller(&caller);
                caller.conn_id = conn->id;
                have_caller = true;
                lock(&conn->lock);
                continue;
            }
            int r = admit(conn, &caller);
            if (r == HB_BLOCK) {
                if (frame_here) {
                    // Give the frame back unconsumed; the guest writes it
                    // again, so no reported byte waits unadmitted.
                    drop_assembly(conn);
                    consumed = frame_begin;
                    frame_here = false;
                } else {
                    conn->held_blocked = true;
                }
                if (consumed) {
                    ret = (ssize_t) consumed;
                    break;
                }
                if (nonblock) {
                    ret = _EAGAIN;
                    break;
                }
                int e = conn_sleep(conn);
                if (e == _EBADF)
                    gone = true;
                if (e < 0) {
                    ret = e;
                    break;
                }
                continue;
            }
            drop_assembly(conn);
            if (r < 0) {
                // Report the frames before the bad one; the next write fails.
                conn_break(conn, HOSTBUS_CLOSE_PROTOCOL);
                ret = frame_begin ? (ssize_t) frame_begin : _EPROTO;
                break;
            }
            frame_begin = consumed;
            frame_here = false;
        }
        if (consumed == size) {
            ret = (ssize_t) consumed;
            break;
        }
        if (conn->ahave < TB_HDR_SIZE) {
            if (conn->ahave == 0) {
                frame_begin = consumed;
                frame_here = true;
                conn->frame_pid = me;
            }
            size_t n = TB_HDR_SIZE - conn->ahave;
            if (n > size - consumed)
                n = size - consumed;
            memcpy(conn->ahdr + conn->ahave, in + consumed, n);
            conn->ahave += n;
            consumed += n;
            if (conn->ahave < TB_HDR_SIZE)
                continue;
            tb_hdr_decode(&conn->h, conn->ahdr);
            if (tb_check_guest_hdr(&conn->h) < 0) {
                conn_break(conn, HOSTBUS_CLOSE_PROTOCOL);
                conn->ahave = 0;
                ret = frame_begin ? (ssize_t) frame_begin : _EPROTO;
                break;
            }
            if (frame_here && frame_would_block(conn)) {
                // No reply slot or work-item room: leave the frame
                // unconsumed so that CANCEL, CLOSE and CREDIT still pass.
                conn->ahave = 0;
                consumed = frame_begin;
                frame_here = false;
                if (consumed) {
                    ret = (ssize_t) consumed;
                    break;
                }
                if (nonblock) {
                    ret = _EAGAIN;
                    break;
                }
                int e = conn_sleep(conn);
                if (e == _EBADF)
                    gone = true;
                if (e < 0) {
                    ret = e;
                    break;
                }
                continue;
            }
            if (frame_here && conn->h.len > 0 && !budget_room(conn->h.len)) {
                // The bus-wide budget is spent: hand the frame back. Memory
                // frees on other connections, which do not wake this one, so
                // a blocking writer looks again after a short sleep.
                conn->ahave = 0;
                consumed = frame_begin;
                frame_here = false;
                if (consumed) {
                    ret = (ssize_t) consumed;
                    break;
                }
                if (nonblock) {
                    ret = _EAGAIN;
                    break;
                }
                struct timespec pause = {0, HB_BUDGET_WAIT_MS * 1000000L};
                int e = conn_sleep_timed(conn, &pause);
                if (e == _EBADF)
                    gone = true;
                if (e < 0) {
                    ret = e;
                    break;
                }
                continue;
            }
            conn->apay_have = 0;
            if (conn->h.len == 0) {
                conn->held = true;
                continue;
            }
            conn->apay = malloc(conn->h.len);
            if (conn->apay == NULL) {
                conn_break(conn, HOSTBUS_CLOSE_PROTOCOL);
                ret = _ENOMEM;
                break;
            }
            conn->apay_charge = conn->h.len;
            budget_add(conn->apay_charge);
            continue;
        }
        size_t n = conn->h.len - conn->apay_have;
        if (n > size - consumed)
            n = size - consumed;
        memcpy(conn->apay + conn->apay_have, in + consumed, n);
        conn->apay_have += n;
        consumed += n;
        if (conn->apay_have == conn->h.len)
            conn->held = true;
    }
    bool readable = !list_empty(&conn->out) || !list_empty(&conn->grants) || conn->broken;
    unlock(&conn->lock);
    if (readable && !gone)
        poll_wakeup(fd, POLL_READ);
    conn_release(conn);
    return ret;
}

static int hb_poll(struct fd *fd) {
    struct hb_conn *conn = fd->data;
    int types = 0;
    lock(&conn->lock);
    if (conn->cur_valid || !list_empty(&conn->out) || !list_empty(&conn->grants))
        types |= POLL_READ;
    if (conn->broken)
        types |= POLL_READ | POLL_HUP;
    else if (conn_writable(conn))
        types |= POLL_WRITE;
    unlock(&conn->lock);
    return types;
}

struct dev_ops hostbus_dev = {
    .open = hb_open,
    .fd.read = hb_read,
    .fd.write = hb_write,
    .fd.poll = hb_poll,
    .fd.close = hb_close,
};

// ---- provider API ----

static int provider_lock(struct hostbus_chan *chan) {
    lock(&chan->conn->lock);
    if (chan->conn->dead || chan->conn->broken) {
        unlock(&chan->conn->lock);
        return -EPIPE;
    }
    return 0;
}

static void provider_unlock(struct hostbus_chan *chan, bool wake) {
    unlock(&chan->conn->lock);
    if (wake)
        conn_wake(chan->conn, POLL_READ);
}

int hostbus_break_connection(struct hostbus_chan *chan) {
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    conn_break(chan->conn, HOSTBUS_CLOSE_PROTOCOL);
    provider_unlock(chan, true);
    return 0;
}

int hostbus_reply(struct hostbus_chan *chan, uint32_t id, const void *buf, size_t len) {
    if (len > TB_MAX_PAYLOAD)
        return -EMSGSIZE;
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    if (id == 0) {
        if (!chan->call) {
            unlock(&chan->conn->lock);
            return -EINVAL;
        }
        if (chan->done) {
            unlock(&chan->conn->lock);
            return -ECANCELED;
        }
        chan->bytes_out += len;
        chan_end_with(chan, TB_REPLY, 0, buf, len, HOSTBUS_CLOSE_DONE);
    } else {
        struct hb_req *r = find_req(chan, id);
        if (r == NULL) {
            unlock(&chan->conn->lock);
            return -ECANCELED;
        }
        chan->bytes_out += len;
        conn_push(chan->conn, TB_REPLY, TB_F_END | (r->binary ? TB_F_BINARY : 0), chan->id, id,
                buf, len, true, false, false);
        list_remove(&r->link);
        free(r);
    }
    provider_unlock(chan, true);
    return 0;
}

int hostbus_fail(struct hostbus_chan *chan, uint32_t id, int err_host, const char *code, const char *message) {
    int linux_errno = err_host > 0 ? -err_map(err_host) : 5; // EIO
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    if (id == 0) {
        if (chan->done) {
            unlock(&chan->conn->lock);
            return -ECANCELED;
        }
        chan_end_error(chan, linux_errno, code ? code : "provider", message, HOSTBUS_CLOSE_DONE);
    } else {
        struct hb_req *r = find_req(chan, id);
        if (r == NULL) {
            unlock(&chan->conn->lock);
            return -ECANCELED;
        }
        push_error(chan->conn, chan->id, id, linux_errno, code ? code : "provider", message, true, false);
        list_remove(&r->link);
        free(r);
    }
    provider_unlock(chan, true);
    return 0;
}

static long send_counted(struct hostbus_chan *chan, uint8_t type, const void *buf, size_t len, bool whole) {
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    struct hb_conn *conn = chan->conn;
    if (chan->done || chan->call || (type == TB_DATA && chan->provider_eof)) {
        unlock(&conn->lock);
        return chan->done ? -EPIPE : -EINVAL;
    }
    size_t room = chan->out_credit;
    size_t conn_room = conn->queued < HB_QUEUE_LIMIT ? HB_QUEUE_LIMIT - conn->queued : 0;
    if (conn_room < room)
        room = conn_room;
    if (chan->in_open)
        room = 0; // OPENED goes first; writable follows it
    size_t n = len < room ? len : room;
    if (whole && n < len)
        n = 0;
    if (n == 0 && len > 0) {
        chan->want_writable = true;
        if (conn_room < len)
            conn->limit_blocked = true;
        unlock(&conn->lock);
        return -EAGAIN;
    }
    size_t off = 0;
    while (off < n) {
        size_t chunk = n - off < TB_MAX_PAYLOAD ? n - off : TB_MAX_PAYLOAD;
        if (!conn_push(conn, type, 0, chan->id, 0, (const uint8_t *) buf + off, chunk, false, false, true))
            break;
        off += chunk;
    }
    chan->out_credit -= (uint32_t) off;
    chan->bytes_out += off;
    if (off < len)
        chan->want_writable = true;
    provider_unlock(chan, off > 0);
    return (long) off;
}

long hostbus_send(struct hostbus_chan *chan, const void *buf, size_t len) {
    return send_counted(chan, TB_DATA, buf, len, false);
}

int hostbus_emit(struct hostbus_chan *chan, const void *json, size_t len) {
    if (len > TB_MAX_PAYLOAD)
        return -EMSGSIZE;
    long r = send_counted(chan, TB_EVENT, json, len, true);
    return r < 0 ? (int) r : 0;
}

int hostbus_send_eof(struct hostbus_chan *chan) {
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    if (chan->done || chan->call || chan->provider_eof) {
        unlock(&chan->conn->lock);
        return chan->done ? -EPIPE : -EINVAL;
    }
    chan->provider_eof = true;
    conn_push(chan->conn, TB_DATA, TB_F_EOF, chan->id, 0, NULL, 0, false, false, false);
    provider_unlock(chan, true);
    return 0;
}

int hostbus_ack(struct hostbus_chan *chan, size_t bytes) {
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    grant_credit(chan, bytes);
    provider_unlock(chan, true);
    return 0;
}

int hostbus_close(struct hostbus_chan *chan, int err_host) {
    int err = provider_lock(chan);
    if (err < 0)
        return err;
    if (chan->done) {
        unlock(&chan->conn->lock);
        return 0;
    }
    if (err_host)
        chan_end_error(chan, err_host > 0 ? -err_map(err_host) : 5, "provider", "closed by the provider",
                HOSTBUS_CLOSE_DONE);
    else
        chan_end_with(chan, chan->call ? TB_REPLY : TB_CLOSE, 0, NULL, 0, HOSTBUS_CLOSE_DONE);
    provider_unlock(chan, true);
    return 0;
}

// ---- policy and audit ----

void hostbus_set_policy(hostbus_policy_fn fn, void *ctx) {
    bus_ensure();
    lock(&bus.lock);
    bus.policy = fn;
    bus.policy_ctx = ctx;
    unlock(&bus.lock);
}

void hostbus_set_audit(hostbus_audit_fn fn, void *ctx) {
    bus_ensure();
    lock(&bus.lock);
    bus.audit = fn;
    bus.audit_ctx = ctx;
    unlock(&bus.lock);
}

bool hostbus_policy_waiting(uint64_t token) {
    bus_ensure();
    bool found = false;
    lock(&bus.lock);
    struct hb_work *w;
    list_for_each_entry(&bus.deferred, w, link) {
        if (w->token == token) {
            found = true;
            break;
        }
    }
    unlock(&bus.lock);
    return found;
}

int hostbus_policy_complete(uint64_t token, int decision) {
    bus_ensure();
    lock(&bus.lock);
    struct hb_work *w;
    list_for_each_entry(&bus.deferred, w, link) {
        if (w->token == token) {
            list_remove(&w->link);
            w->decided = true;
            w->decision = decision == HOSTBUS_ALLOW ? HOSTBUS_ALLOW : HOSTBUS_DENY;
            list_add_tail(&bus.work, &w->link);
            notify(&bus.cond);
            unlock(&bus.lock);
            return 0;
        }
    }
    unlock(&bus.lock);
    return -ENOENT;
}

static void audit(const struct hostbus_caller *caller, struct hostbus_chan *chan,
        const char *operation, const char *request, int decision, int err) {
    lock(&bus.lock);
    hostbus_audit_fn fn = bus.audit;
    void *ctx = bus.audit_ctx;
    unlock(&bus.lock);
    if (fn == NULL)
        return;
    lock(&chan->conn->lock);
    uint64_t bytes_in = chan->bytes_in, bytes_out = chan->bytes_out;
    unlock(&chan->conn->lock);
    struct hostbus_audit_record rec = {
        .caller = caller, .service = chan->svc->name, .method = chan->method_name,
        .operation = operation, .request = request, .decision = decision, .err = err,
        .bytes_in = bytes_in, .bytes_out = bytes_out,
    };
    fn(ctx, &rec);
}

// Returns the decision, or HOSTBUS_DEFER after parking w (bus thread).
static int decide(struct hb_work *w, const char *operation, const char *request) {
    struct hostbus_chan *chan = w->chan;
    if (w->decided)
        return w->decision;
    if (chan->svc->flags & HOSTBUS_SVC_TRUSTED)
        return HOSTBUS_ALLOW;
    lock(&bus.lock);
    hostbus_policy_fn fn = bus.policy;
    void *ctx = bus.policy_ctx;
    uint64_t token = bus.next_token++;
    unlock(&bus.lock);
    if (fn == NULL)
        return HOSTBUS_DENY;
    if (request == NULL)
        chan->policy_token = token; // the open or call; the provider sees it after
    struct hostbus_policy_request req = {
        .caller = &w->caller, .service = chan->svc->name, .method = chan->method_name,
        .operation = operation, .request = request, .token = token,
        .params = w->data, .params_len = w->len, .binary = w->binary,
    };
    // Park the item before asking: a policy may complete the decision from
    // another thread, or inside the callback, before it returns DEFER.
    w->token = token;
    chan->deferred = true;
    chan->deferred_work = w;
    lock(&bus.lock);
    list_add_tail(&bus.deferred, &w->link);
    unlock(&bus.lock);
    int d = fn(ctx, &req);
    if (d == HOSTBUS_DEFER)
        return HOSTBUS_DEFER; // on bus.deferred, or already back on bus.work
    // Answered at once: take the item back from whichever list holds it. A
    // policy that also completed the token is ignored.
    lock(&bus.lock);
    list_remove_safe(&w->link);
    unlock(&bus.lock);
    chan->deferred = false;
    chan->deferred_work = NULL;
    w->decided = false;
    return d == HOSTBUS_ALLOW ? HOSTBUS_ALLOW : HOSTBUS_DENY;
}

// ---- bus thread ----

static bool chan_done(struct hostbus_chan *chan) {
    lock(&chan->conn->lock);
    bool done = chan->done;
    unlock(&chan->conn->lock);
    return done;
}

static void end_with_error(struct hostbus_chan *chan, uint32_t id, int linux_errno,
        const char *code, const char *message) {
    struct hb_conn *conn = chan->conn;
    lock(&conn->lock);
    if (id == 0) {
        chan_end_error(chan, linux_errno, code, message, HOSTBUS_CLOSE_DONE);
    } else {
        struct hb_req *r = find_req(chan, id);
        if (r) {
            push_error(conn, chan->id, id, linux_errno, code, message, true, false);
            list_remove(&r->link);
            free(r);
        }
    }
    unlock(&conn->lock);
    conn_wake(conn, POLL_READ);
}

// Returns true when the item was parked behind a deferred decision.
static bool do_open(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    if (chan_done(chan))
        return false;
    const char *op = chan->call ? "call" : "open";
    int d = decide(w, op, NULL);
    if (d == HOSTBUS_DEFER)
        return true;
    if (!(chan->svc->flags & HOSTBUS_SVC_TRUSTED))
        audit(&w->caller, chan, op, NULL, d, 0);
    if (d != HOSTBUS_ALLOW) {
        end_with_error(chan, 0, -_EACCES, "denied", "refused by policy");
        return false;
    }
    struct hb_conn *conn = chan->conn;
    lock(&conn->lock);
    chan->in_open = true;
    unlock(&conn->lock);
    int r = chan->svc->ops->open ? chan->svc->ops->open(chan->svc->ctx, chan, chan->method_name, w->data, w->len) : -ENOSYS;
    lock(&conn->lock);
    chan->in_open = false;
    if (r == 0) {
        chan->provider_open = true;
        if (!chan->call && !chan->done) {
            char buf[48];
            int n = snprintf(buf, sizeof(buf), "{\"window\":%u}", TB_WINDOW);
            conn_push(conn, TB_OPENED, 0, chan->id, 0, buf, (size_t) n, false, false, false);
            if (chan->want_writable)
                schedule_writable(chan);
        }
    } else if (!chan->done) {
        int linux_errno = r < 0 ? -err_map(-r) : 5;
        chan_end_error(chan, linux_errno, "provider", "refused by the provider", HOSTBUS_CLOSE_DONE);
    }
    unlock(&conn->lock);
    conn_wake(conn, POLL_READ);
    return false;
}

static bool do_request(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    struct hb_conn *conn = chan->conn;
    lock(&conn->lock);
    bool pending = !chan->done && find_req(chan, w->id) != NULL;
    unlock(&conn->lock);
    if (!pending || !chan->provider_open)
        return false;
    int d = decide(w, "request", w->name);
    if (d == HOSTBUS_DEFER)
        return true;
    if (!(chan->svc->flags & HOSTBUS_SVC_TRUSTED))
        audit(&w->caller, chan, "request", w->name, d, 0);
    if (d != HOSTBUS_ALLOW) {
        end_with_error(chan, w->id, -_EACCES, "denied", "refused by policy");
        return false;
    }
    if (chan->svc->ops->request == NULL) {
        end_with_error(chan, w->id, -_ENOSYS, "no-service", "service takes no requests");
        return false;
    }
    chan->svc->ops->request(chan->svc->ctx, chan, w->id, w->name, w->data, w->len);
    return false;
}

static void do_data(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    if (!chan->provider_open || chan_done(chan))
        return;
    if (chan->svc->ops->data)
        chan->svc->ops->data(chan->svc->ctx, chan, w->data, w->len, w->eof);
    if (!(chan->svc->flags & HOSTBUS_SVC_MANUAL_CREDIT) && w->len > 0) {
        lock(&chan->conn->lock);
        grant_credit(chan, w->len);
        unlock(&chan->conn->lock);
        conn_wake(chan->conn, POLL_READ);
    }
}

static void drop_parked(struct hostbus_chan *chan) {
    if (chan->deferred) {
        lock(&bus.lock);
        list_remove_safe(&chan->deferred_work->link);
        unlock(&bus.lock);
        work_free(chan->deferred_work);
        chan->deferred_work = NULL;
        chan->deferred = false;
    }
    struct hb_work *w, *tmp;
    list_for_each_entry_safe(&chan->parked, w, tmp, link) {
        list_remove(&w->link);
        if (w == &chan->writable_work) {
            lock(&chan->conn->lock);
            chan->writable_queued = false;
            unlock(&chan->conn->lock);
        }
        work_free(w);
    }
}

static void do_close(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    drop_parked(chan);
    if (chan->provider_open) {
        chan->provider_open = false;
        if (!(chan->svc->flags & HOSTBUS_SVC_TRUSTED))
            audit(&chan->caller, chan, "close", NULL, -1, w->reason);
        if (chan->svc->ops->close)
            chan->svc->ops->close(chan->svc->ctx, chan, w->reason);
    }
}

static void do_lifecycle(struct hb_work *w) {
    size_t n = __atomic_load_n(&bus.n_services, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        const struct hostbus_service *s = bus.services[i];
        if (s->ops->lifecycle)
            s->ops->lifecycle(s->ctx, (int) w->id);
    }
}

// Runs one item. Returns true when it was parked (ownership moved).
static bool run_one(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    if (chan && chan->deferred && w->type != W_CLOSE && !w->decided) {
        list_add_tail(&chan->parked, &w->link);
        return true;
    }
    if (w->decided && chan) {
        chan->deferred = false;
        chan->deferred_work = NULL;
    }
    switch (w->type) {
        case W_OPEN:
            if (do_open(w))
                return true;
            break;
        case W_REQUEST:
            if (do_request(w))
                return true;
            break;
        case W_DATA:
            do_data(w);
            break;
        case W_CANCEL:
            if (chan->provider_open && chan->svc->ops->cancel)
                chan->svc->ops->cancel(chan->svc->ctx, chan, w->id);
            break;
        case W_WRITABLE:
            lock(&chan->conn->lock);
            chan->writable_queued = false;
            bool done = chan->done;
            unlock(&chan->conn->lock);
            if (!done && chan->provider_open && chan->svc->ops->writable)
                chan->svc->ops->writable(chan->svc->ctx, chan);
            break;
        case W_CLOSE:
            do_close(w);
            break;
        case W_LIFECYCLE:
            do_lifecycle(w);
            break;
    }
    return false;
}

static void process(struct hb_work *w) {
    struct hostbus_chan *chan = w->chan;
    bool close = w->type == W_CLOSE;
    if (chan)
        hostbus_chan_retain(chan);
    if (!run_one(w))
        work_free(w);
    while (chan && !chan->deferred && !list_empty(&chan->parked)) {
        struct hb_work *p = list_first_entry(&chan->parked, struct hb_work, link);
        list_remove(&p->link);
        if (!run_one(p))
            work_free(p);
    }
    if (chan) {
        if (close)
            hostbus_chan_release(chan); // the channel's own reference
        hostbus_chan_release(chan);
    }
}

static void handle_timeout(struct hostbus_chan *chan) {
    struct hb_conn *conn = chan->conn;
    lock(&conn->lock);
    if (!chan->done) {
        struct hb_work *w = work_new(W_CANCEL, chan, 0);
        if (w)
            work_queue(w);
        chan_end_error(chan, -_ETIMEDOUT, "timeout", "call timed out", HOSTBUS_CLOSE_TIMEOUT);
    }
    unlock(&conn->lock);
    conn_wake(conn, POLL_READ);
}

static void *bus_thread(void *arg) {
    (void) arg;
    lock(&bus.lock);
    for (;;) {
        uint64_t now = now_ns();
        uint64_t next = UINT64_MAX;
        struct hostbus_chan *expired = NULL, *c;
        list_for_each_entry(&bus.timed, c, timed_link) {
            if (c->deadline_ns <= now) {
                expired = c;
                break;
            }
            if (c->deadline_ns < next)
                next = c->deadline_ns;
        }
        if (expired) {
            list_remove(&expired->timed_link);
            hostbus_chan_retain(expired);
            unlock(&bus.lock);
            handle_timeout(expired);
            hostbus_chan_release(expired);
            lock(&bus.lock);
            continue;
        }
        if (!list_empty(&bus.work)) {
            struct hb_work *w = list_first_entry(&bus.work, struct hb_work, link);
            list_remove(&w->link);
            unlock(&bus.lock);
            process(w);
            lock(&bus.lock);
            continue;
        }
        if (next == UINT64_MAX) {
            wait_for_ignore_signals(&bus.cond, &bus.lock, NULL);
        } else {
            uint64_t d = next - now;
            struct timespec ts = {.tv_sec = (time_t) (d / 1000000000ull), .tv_nsec = (long) (d % 1000000000ull)};
            wait_for_ignore_signals(&bus.cond, &bus.lock, &ts);
        }
    }
    return NULL;
}

static void bus_thread_start(void) {
    lock(&bus.lock);
    if (!bus.thread_started) {
        sigset_t block, old;
        sigemptyset(&block);
        int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE, SIGCHLD, SIGALRM, SIGWINCH, SIGUSR1, SIGUSR2};
        for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
            sigaddset(&block, sigs[i]);
        pthread_sigmask(SIG_BLOCK, &block, &old);
        if (pthread_create(&bus.thread, NULL, bus_thread, NULL) == 0) {
            pthread_detach(bus.thread);
            bus.thread_started = true;
        }
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    unlock(&bus.lock);
}

// ---- lifecycle ----

static void lifecycle(int event) {
    bus_ensure();
    struct hb_work *w = work_new(W_LIFECYCLE, NULL, 0);
    if (w) {
        w->id = (uint32_t) event;
        work_queue(w);
    }
    struct hb_conn **wake = NULL;
    size_t n = 0, cap = 0;
    lock(&bus.conns_lock);
    bus.lc_event = event;
    unsigned seq = __atomic_add_fetch(&bus.lc_seq, 1, __ATOMIC_ACQ_REL);
    struct hb_conn *conn;
    list_for_each_entry(&bus.conns, conn, conn_link) {
        bool any = false;
        lock(&conn->lock);
        struct hostbus_chan *chan;
        list_for_each_entry(&conn->chans, chan, link) {
            if (!chan->lifecycle_sub || chan->done)
                continue;
            chan->lc_event = event;
            chan->lc_seq = seq;
            grant_list_add(conn, chan);
            any = true;
        }
        unlock(&conn->lock);
        if (any) {
            if (n == cap) {
                size_t ncap = cap ? cap * 2 : 8;
                struct hb_conn **grown = realloc(wake, ncap * sizeof(*wake));
                if (grown == NULL)
                    continue;
                wake = grown;
                cap = ncap;
            }
            conn_retain(conn);
            wake[n++] = conn;
        }
    }
    unlock(&bus.conns_lock);
    for (size_t i = 0; i < n; i++) {
        conn_wake(wake[i], POLL_READ);
        conn_release(wake[i]);
    }
    free(wake);
}

void hostbus_suspend(void) { lifecycle(HOSTBUS_SUSPEND); }
void hostbus_resume(void) { lifecycle(HOSTBUS_RESUME); }

// ---- built-in "bus" service ----

__attribute__((format(printf, 4, 5)))
static int append(char *buf, size_t cap, size_t *len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t) n >= cap - *len)
        return -1;
    *len += (size_t) n;
    return 0;
}

static const char *kind_name(enum hostbus_method_kind k) {
    return k == HOSTBUS_CALL ? "call" : k == HOSTBUS_STREAM ? "stream" : "events";
}

static int bus_list(char *buf, size_t cap, size_t *len) {
    *len = 0;
    if (append(buf, cap, len, "{\"version\":%u,\"services\":[", TB_VERSION) < 0)
        return -1;
    size_t n = __atomic_load_n(&bus.n_services, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        const struct hostbus_service *s = bus.services[i];
        if (append(buf, cap, len, "%s{\"name\":\"%s\",\"version\":%u,\"methods\":[",
                i ? "," : "", s->name, s->version) < 0)
            return -1;
        for (size_t j = 0; j < s->n_methods; j++) {
            if (append(buf, cap, len, "%s{\"name\":\"%s\",\"kind\":\"%s\"}", j ? "," : "",
                    s->methods[j].name, kind_name(s->methods[j].kind)) < 0)
                return -1;
        }
        if (append(buf, cap, len, "],\"capabilities\":%s}",
                s->capabilities ? s->capabilities : "[]") < 0)
            return -1;
    }
    return append(buf, cap, len, "]}");
}

static int bus_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    (void) params;
    (void) len;
    if (strcmp(method, "lifecycle") == 0)
        return 0;
    char *buf = malloc(TB_MAX_PAYLOAD);
    if (buf == NULL)
        return -ENOMEM;
    size_t n = 0;
    int err = 0;
    if (strcmp(method, "list") == 0) {
        if (bus_list(buf, TB_MAX_PAYLOAD, &n) < 0)
            err = -EMSGSIZE;
    } else {
        struct hb_conn *conn = chan->conn;
        lock(&conn->lock);
        int r = snprintf(buf, TB_MAX_PAYLOAD,
                "{\"queued\":%zu,\"high_water\":%zu,\"queue_limit\":%u,\"slots\":%u,"
                "\"slot_limit\":%u,\"channels\":%u,\"channel_limit\":%u,\"errors\":%u}",
                conn->queued, conn->high_water, HB_QUEUE_LIMIT, conn->n_slots,
                HB_MAX_SLOTS, conn->n_channels, HB_MAX_CHANNELS, conn->n_errslots);
        unlock(&conn->lock);
        n = r > 0 ? (size_t) r : 0;
    }
    if (err == 0)
        hostbus_reply(chan, 0, buf, n);
    free(buf);
    return err;
}

static const struct hostbus_method bus_methods[] = {
    {"list", HOSTBUS_CALL},
    {"stats", HOSTBUS_CALL},
    {"lifecycle", HOSTBUS_EVENTS},
};

static const struct hostbus_service_ops bus_ops = {
    .open = bus_open,
};

static const struct hostbus_service bus_service = {
    .name = "bus",
    .version = 1,
    .capabilities = "[\"lifecycle\",\"stats\"]",
    .methods = bus_methods,
    .n_methods = sizeof(bus_methods) / sizeof(bus_methods[0]),
    .ops = &bus_ops,
    .flags = HOSTBUS_SVC_TRUSTED,
};

static pthread_once_t init_once = PTHREAD_ONCE_INIT;

static void init_once_fn(void) {
    bus_ensure();
    hostbus_register(&bus_service);
    bus.dev_err = dyn_dev_register(&hostbus_dev, DEV_CHAR, DYN_DEV_MAJOR, DEV_HOSTBUS_MINOR);
}

int hostbus_init(void) {
    pthread_once(&init_once, init_once_fn);
    return bus.dev_err;
}
