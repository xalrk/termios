// /dev/fuse: the request queue between guest threads that use a FUSE mount
// and the guest daemon that serves it. Protocol notes are in docs/FUSE.md;
// the lock order is in fs/fuse.h.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "fs/fuse.h"
#include "fs/poll.h"

#define FUSE_MAX_PENDING 256
#define FUSE_WAIT_SLICE_S 1
#define FUSE_FORGET_BATCH_MAX 1024
#define FUSE_MAX_PAGES_ 255

// Negotiation offer. Everything else is left off: the kernel side has no page
// cache, no locks forwarding, no splice and no READDIRPLUS.
#define FUSE_OFFERED_FLAGS (FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | \
        FUSE_BIG_WRITES | FUSE_PARALLEL_DIROPS | FUSE_MAX_PAGES)

uint64_t fuse_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

static atomic_int next_conn_id;

struct fuse_conn *fuse_conn_new(void) {
    struct fuse_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL)
        return NULL;
    lock_init(&conn->lock);
    cond_init(&conn->readers);
    cond_init(&conn->space);
    cond_init(&conn->init_wait);
    cond_init(&conn->flock_wait);
    conn->refs = 1;
    conn->connected = true;
    conn->id = atomic_fetch_add(&next_conn_id, 1);
    conn->dev = dev_make(0, 0x100 + (conn->id & 0xfff));
    conn->next_unique = 2;
    list_init(&conn->pending);
    list_init(&conn->processing);
    list_init(&conn->interrupts);
    conn->max_pending = FUSE_MAX_PENDING;
    conn->forget_batch = 16;
    conn->minor = FUSE_TERMIOS_MINOR;
    conn->max_write = 4096;
    conn->max_read = 32 * 4096;
    return conn;
}

void fuse_conn_get_locked(struct fuse_conn *conn) {
    conn->refs++;
}

void fuse_conn_put(struct fuse_conn *conn) {
    lock(&conn->lock);
    bool last = --conn->refs == 0;
    unlock(&conn->lock);
    if (!last)
        return;
    // Every request list is empty: the last reference goes away only after
    // both the mount and every device descriptor are gone, and either one
    // leaving aborts the connection.
    fuse_cache_free(conn);
    free(conn->forgets);
    free(conn->devs);
    cond_destroy(&conn->readers);
    cond_destroy(&conn->space);
    cond_destroy(&conn->init_wait);
    cond_destroy(&conn->flock_wait);
    free(conn);
}

// ===== requests =====

struct fuse_req *fuse_req_new(uint32_t opcode, uint64_t nodeid,
        const void *a1, size_t l1, const void *a2, size_t l2,
        const void *a3, size_t l3, size_t out_max, bool out_var) {
    struct fuse_req *req = calloc(1, sizeof(*req));
    if (req == NULL)
        return NULL;
    req->in_len = sizeof(struct fuse_in_header) + l1 + l2 + l3;
    req->in = malloc(req->in_len);
    if (out_max != 0)
        req->out = calloc(1, out_max);
    if (req->in == NULL || (out_max != 0 && req->out == NULL)) {
        free(req->in);
        free(req->out);
        free(req);
        return NULL;
    }
    struct fuse_in_header *h = req->in;
    *h = (struct fuse_in_header) {
        .len = (uint32_t) req->in_len,
        .opcode = opcode,
        .nodeid = nodeid,
        .uid = current ? current->euid : 0,
        .gid = current ? current->egid : 0,
        .pid = current ? (uint32_t) current->pid : 0,
    };
    char *p = (char *) (h + 1);
    if (l1) { memcpy(p, a1, l1); p += l1; }
    if (l2) { memcpy(p, a2, l2); p += l2; }
    if (l3) { memcpy(p, a3, l3); p += l3; }
    req->opcode = opcode;
    req->nodeid = nodeid;
    req->out_max = out_max;
    req->out_var = out_var;
    req->state = FUSE_REQ_NEW;
    cond_init(&req->cond);
    return req;
}

void fuse_req_free(struct fuse_req *req) {
    if (req == NULL)
        return;
    cond_destroy(&req->cond);
    free(req->in);
    free(req->out);
    free(req);
}

static void queue_locked(struct fuse_conn *conn, struct fuse_req *req) {
    req->unique = conn->next_unique;
    conn->next_unique += 2;
    ((struct fuse_in_header *) req->in)->unique = req->unique;
    req->state = FUSE_REQ_PENDING;
    req->start_ns = fuse_now_ns();
    list_add_tail(&conn->pending, &req->link);
    conn->npending++;
    conn->nrequests++;
    conn->wake_pollers = true;
    notify(&conn->readers);
}

static void queue_interrupt_locked(struct fuse_conn *conn, struct fuse_req *req) {
    if (req->intr_queued || conn->no_interrupt || !conn->connected)
        return;
    req->intr_queued = true;
    list_add_tail(&conn->interrupts, &req->intr_link);
    conn->ninterrupts++;
    conn->wake_pollers = true;
    notify(&conn->readers);
}

static void release_after_abandon_locked(struct fuse_conn *conn, uint32_t opcode, uint64_t nodeid, uint64_t fh) {
    struct fuse_release_in in = {.fh = fh};
    struct fuse_req *rel = fuse_req_new(opcode, nodeid, &in, sizeof(in), NULL, 0, NULL, 0, 0, false);
    if (rel != NULL)
        fuse_send_background_locked(conn, rel);
}

// The waiter left after a fatal signal. Undo what a successful reply created
// in the daemon so that its lookup counts and open handles do not leak.
static void abandoned_cleanup_locked(struct fuse_conn *conn, struct fuse_req *req) {
    if (req->error != 0 || req->out_len == 0)
        return;
    switch (req->opcode) {
        case FUSE_LOOKUP: case FUSE_MKNOD: case FUSE_MKDIR:
        case FUSE_SYMLINK: case FUSE_LINK: case FUSE_CREATE: {
            struct fuse_entry_out *e = req->out;
            if (e->nodeid != 0)
                fuse_queue_forget_locked(conn, e->nodeid, 1);
            if (req->opcode == FUSE_CREATE && req->out_len >= sizeof(*e) + sizeof(struct fuse_open_out)) {
                struct fuse_open_out *o = (void *) (e + 1);
                release_after_abandon_locked(conn, FUSE_RELEASE, e->nodeid, o->fh);
            }
            break;
        }
        case FUSE_OPEN: case FUSE_OPENDIR: {
            struct fuse_open_out *o = req->out;
            release_after_abandon_locked(conn,
                    req->opcode == FUSE_OPEN ? FUSE_RELEASE : FUSE_RELEASEDIR, req->nodeid, o->fh);
            break;
        }
    }
}

static void complete_locked(struct fuse_conn *conn, struct fuse_req *req) {
    req->state = FUSE_REQ_DONE;
    list_remove_safe(&req->link);
    list_remove_safe(&req->intr_link);
    req->intr_queued = false;
    if (req->end)
        req->end(conn, req);
    if (req->background || req->abandoned) {
        if (req->abandoned && req->end == NULL)
            abandoned_cleanup_locked(conn, req);
        fuse_req_free(req);
    } else {
        notify(&req->cond);
    }
}

void fuse_conn_abort_locked(struct fuse_conn *conn, int err) {
    if (!conn->connected)
        return;
    conn->connected = false;
    while (!list_empty(&conn->pending)) {
        struct fuse_req *req = list_first_entry(&conn->pending, struct fuse_req, link);
        req->error = err;
        complete_locked(conn, req);
    }
    while (!list_empty(&conn->processing)) {
        struct fuse_req *req = list_first_entry(&conn->processing, struct fuse_req, link);
        req->error = err;
        complete_locked(conn, req);
    }
    while (!list_empty(&conn->interrupts)) {
        struct fuse_req *req = list_first_entry(&conn->interrupts, struct fuse_req, intr_link);
        list_remove(&req->intr_link);
        req->intr_queued = false;
    }
    conn->npending = 0;
    conn->nprocessing = 0;
    conn->nforgets = 0;
    notify(&conn->readers);
    notify(&conn->space);
    notify(&conn->init_wait);
    notify(&conn->flock_wait);
}

void fuse_send_background_locked(struct fuse_conn *conn, struct fuse_req *req) {
    req->background = true;
    if (!conn->connected) {
        req->error = _ENOTCONN;
        req->state = FUSE_REQ_DONE;
        if (req->end)
            req->end(conn, req);
        fuse_req_free(req);
        return;
    }
    queue_locked(conn, req);
}

void fuse_send_background(struct fuse_conn *conn, struct fuse_req *req) {
    lock(&conn->lock);
    fuse_send_background_locked(conn, req);
    unlock(&conn->lock);
    fuse_wake_pollers(conn);
}

void fuse_queue_forget_locked(struct fuse_conn *conn, uint64_t nodeid, uint64_t nlookup) {
    if (!conn->connected || nlookup == 0 || nodeid == FUSE_ROOT_ID)
        return;
    if (conn->nforgets == conn->forgets_cap) {
        size_t cap = conn->forgets_cap ? conn->forgets_cap * 2 : 64;
        struct fuse_forget_ent *n = realloc(conn->forgets, cap * sizeof(*n));
        if (n == NULL)
            return; // the daemon keeps the node; nothing worse happens
        conn->forgets = n;
        conn->forgets_cap = cap;
    }
    conn->forgets[conn->nforgets++] = (struct fuse_forget_ent) {nodeid, nlookup};
    conn->wake_pollers = true;
    notify(&conn->readers);
}

static bool fatal_signal_pending(void) {
    if (current == NULL)
        return false;
    if (current->exiting || current->group == NULL || current->group->doing_group_exit)
        return true;
    bool kill = false;
    if (current->sighand != NULL) {
        lock(&current->sighand->lock);
        kill = sigset_has(current->pending, SIGKILL_);
        unlock(&current->sighand->lock);
    }
    return kill;
}

static bool timed_out_locked(struct fuse_conn *conn, struct fuse_req *req) {
    return conn->timeout_ns != 0 && req->state != FUSE_REQ_DONE &&
        fuse_now_ns() - req->start_ns > conn->timeout_ns;
}

int fuse_send_wait(struct fuse_conn *conn, struct fuse_req **reqp, bool interruptible) {
    struct fuse_req *req = *reqp;
    struct timespec slice = {FUSE_WAIT_SLICE_S, 0};
    int err = 0;
    uint64_t wait_start = fuse_now_ns();

    lock(&conn->lock);
    while (conn->connected && !conn->initialized && req->opcode != FUSE_INIT) {
        err = wait_for(&conn->init_wait, &conn->lock, &slice);
        if (err == _EINTR)
            goto out_unqueued;
        if (conn->timeout_ns != 0 && fuse_now_ns() - wait_start > conn->timeout_ns)
            fuse_conn_abort_locked(conn, _ECONNABORTED);
    }
    if (conn->init_error != 0) {
        err = conn->init_error;
        goto out_unqueued;
    }
    if (!conn->connected) {
        err = _ENOTCONN;
        goto out_unqueued;
    }
    while (conn->connected && conn->npending >= conn->max_pending) {
        err = wait_for(&conn->space, &conn->lock, &slice);
        if (err == _EINTR)
            goto out_unqueued;
    }
    if (!conn->connected) {
        err = _ENOTCONN;
        goto out_unqueued;
    }

    queue_locked(conn, req);
    unlock(&conn->lock);
    fuse_wake_pollers(conn);
    lock(&conn->lock);

    while (req->state != FUSE_REQ_DONE) {
        bool use_signals = interruptible && !req->interrupted;
        int w = use_signals ?
            wait_for(&req->cond, &conn->lock, &slice) :
            wait_for_ignore_signals(&req->cond, &conn->lock, &slice);
        if (req->state == FUSE_REQ_DONE)
            break;
        if (timed_out_locked(conn, req)) {
            fuse_conn_abort_locked(conn, _ECONNABORTED);
            continue;
        }
        if (fatal_signal_pending()) {
            if (req->state == FUSE_REQ_PENDING) {
                list_remove(&req->link);
                conn->npending--;
                notify(&conn->space);
                goto out_unqueued_eintr;
            }
            // Already with the daemon: tell it to stop and let the reply
            // arrive later. The end handler or the abandon cleanup still runs.
            bool wake = !req->interrupted;
            if (!req->interrupted) {
                req->interrupted = true;
                queue_interrupt_locked(conn, req);
            }
            req->abandoned = true;
            unlock(&conn->lock);
            *reqp = NULL;
            if (wake)
                fuse_wake_pollers(conn);
            return _EINTR;
        }
        if (w == _EINTR && use_signals) {
            if (req->state == FUSE_REQ_PENDING) {
                // The daemon never saw it: withdraw it.
                list_remove(&req->link);
                conn->npending--;
                notify(&conn->space);
                goto out_unqueued_eintr;
            }
            req->interrupted = true;
            queue_interrupt_locked(conn, req);
            unlock(&conn->lock);
            fuse_wake_pollers(conn);
            lock(&conn->lock);
        }
    }
    err = req->error;
    unlock(&conn->lock);
    return err;

out_unqueued_eintr:
    err = _EINTR;
out_unqueued:
    req->state = FUSE_REQ_DONE;
    unlock(&conn->lock);
    return err;
}

// ===== the device =====

bool fuse_may_block_locked(struct fuse_conn *conn) {
    if (current == NULL || current->exiting || current->group == NULL ||
            current->group->doing_group_exit)
        return false;
    if (conn->readers_ctx_overflow)
        return false;
    for (unsigned i = 0; i < conn->nreaders_ctx; i++) {
        if (conn->readers_ctx[i].group == (void *) current->group ||
                conn->readers_ctx[i].mem == (void *) current->mem)
            return false;
    }
    return true;
}

static void note_reader_locked(struct fuse_conn *conn) {
    if (current == NULL)
        return;
    for (unsigned i = 0; i < conn->nreaders_ctx; i++) {
        if (conn->readers_ctx[i].group == (void *) current->group &&
                conn->readers_ctx[i].mem == (void *) current->mem)
            return;
    }
    if (conn->nreaders_ctx == FUSE_MAX_READER_CTX) {
        conn->readers_ctx_overflow = true;
        return;
    }
    conn->readers_ctx[conn->nreaders_ctx].group = current->group;
    conn->readers_ctx[conn->nreaders_ctx].mem = current->mem;
    conn->nreaders_ctx++;
}

int fuse_conn_bind_dev(struct fuse_conn *conn, struct fd *dev) {
    lock(&conn->lock);
    if (conn->ndevs == conn->devs_cap) {
        size_t cap = conn->devs_cap ? conn->devs_cap * 2 : 4;
        struct fd **n = realloc(conn->devs, cap * sizeof(*n));
        if (n == NULL) {
            unlock(&conn->lock);
            return _ENOMEM;
        }
        conn->devs = n;
        conn->devs_cap = cap;
    }
    // A descriptor joins one connection once. Callers check dev->data first,
    // but two clones of one new descriptor (or a clone and a mount naming it)
    // can both pass that check: only the first to set it here binds.
    void *unbound = NULL;
    if (!__atomic_compare_exchange_n(&dev->data, &unbound, conn, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        unlock(&conn->lock);
        return _EINVAL;
    }
    conn->devs[conn->ndevs++] = dev;
    conn->refs++;
    unlock(&conn->lock);
    return 0;
}

void fuse_wake_if_needed(struct fuse_conn *conn) {
    lock(&conn->lock);
    bool wake = conn->wake_pollers;
    unlock(&conn->lock);
    if (wake)
        fuse_wake_pollers(conn);
}

void fuse_wake_pollers(struct fuse_conn *conn) {
    struct fd *held[16];
    size_t n = 0;
    lock(&conn->lock);
    conn->wake_pollers = false;
    for (size_t i = 0; i < conn->ndevs && n < 16; i++) {
        struct fd *fd = conn->devs[i];
        // Retain only while the descriptor is alive: a descriptor whose last
        // reference is being dropped waits on conn->lock to unbind itself.
        unsigned r = atomic_load(&fd->refcount);
        while (r != 0 && !atomic_compare_exchange_weak(&fd->refcount, &r, r + 1))
            ;
        if (r != 0)
            held[n++] = fd;
    }
    unlock(&conn->lock);
    for (size_t i = 0; i < n; i++) {
        poll_wakeup(held[i], POLL_READ);
        fd_close(held[i]);
    }
}

static int fuse_dev_open(int major, int minor, struct fd *fd) {
    (void) major;
    if (minor != FUSE_DEV_MINOR)
        return _ENXIO;
    fd->data = NULL;
    return 0;
}

static ssize_t read_interrupt_locked(struct fuse_conn *conn, void *buf) {
    struct fuse_req *req = list_first_entry(&conn->interrupts, struct fuse_req, intr_link);
    list_remove(&req->intr_link);
    struct {
        struct fuse_in_header h;
        struct fuse_interrupt_in in;
    } msg = {
        .h = {
            .len = sizeof(msg),
            .opcode = FUSE_INTERRUPT,
            .unique = req->unique | FUSE_INT_REQ_BIT_,
        },
        .in = {.unique = req->unique},
    };
    memcpy(buf, &msg, sizeof(msg));
    return sizeof(msg);
}

static ssize_t read_forgets_locked(struct fuse_conn *conn, void *buf, size_t size) {
    struct fuse_in_header h = {.unique = conn->next_unique};
    conn->next_unique += 2;
    char *p = buf;
    size_t count;
    if (conn->minor >= 16 && conn->nforgets > 1) {
        count = (size - sizeof(h) - sizeof(struct fuse_batch_forget_in)) / sizeof(struct fuse_forget_one);
        if (count > conn->nforgets)
            count = conn->nforgets;
        if (count > FUSE_FORGET_BATCH_MAX)
            count = FUSE_FORGET_BATCH_MAX;
        struct fuse_batch_forget_in in = {.count = (uint32_t) count};
        h.opcode = FUSE_BATCH_FORGET;
        h.len = sizeof(h) + sizeof(in) + count * sizeof(struct fuse_forget_one);
        memcpy(p, &h, sizeof(h));
        memcpy(p + sizeof(h), &in, sizeof(in));
        struct fuse_forget_one *one = (void *) (p + sizeof(h) + sizeof(in));
        for (size_t i = 0; i < count; i++) {
            struct fuse_forget_one o = {
                .nodeid = conn->forgets[i].nodeid,
                .nlookup = conn->forgets[i].nlookup,
            };
            memcpy(&one[i], &o, sizeof(o));
        }
    } else {
        count = 1;
        struct fuse_forget_in in = {.nlookup = conn->forgets[0].nlookup};
        h.opcode = FUSE_FORGET;
        h.nodeid = conn->forgets[0].nodeid;
        h.len = sizeof(h) + sizeof(in);
        memcpy(p, &h, sizeof(h));
        memcpy(p + sizeof(h), &in, sizeof(in));
    }
    memmove(conn->forgets, conn->forgets + count, (conn->nforgets - count) * sizeof(*conn->forgets));
    conn->nforgets -= count;
    conn->nforgets_sent += count;
    return h.len;
}

static ssize_t fuse_dev_read(struct fd *fd, void *buf, size_t size) {
    struct fuse_conn *conn = fd->data;
    if (conn == NULL)
        return _EPERM;
    if (size < FUSE_MIN_READ_BUFFER)
        return _EINVAL;
    struct timespec slice = {FUSE_WAIT_SLICE_S, 0};
    ssize_t res;
    lock(&conn->lock);
    note_reader_locked(conn);
    for (;;) {
        if (!conn->connected) {
            res = _ENODEV;
            break;
        }
        if (!list_empty(&conn->interrupts)) {
            res = read_interrupt_locked(conn, buf);
            break;
        }
        if (conn->nforgets != 0 && (list_empty(&conn->pending) || conn->forget_batch-- > 0)) {
            res = read_forgets_locked(conn, buf, size);
            break;
        }
        if (conn->forget_batch <= -8)
            conn->forget_batch = 16;
        if (!list_empty(&conn->pending)) {
            struct fuse_req *req = list_first_entry(&conn->pending, struct fuse_req, link);
            list_remove(&req->link);
            conn->npending--;
            notify(&conn->space);
            if (req->in_len > size) {
                req->error = req->opcode == FUSE_SETXATTR ? _E2BIG : _EIO;
                complete_locked(conn, req);
                continue;
            }
            memcpy(buf, req->in, req->in_len);
            res = (ssize_t) req->in_len;
            if (req->no_reply) {
                complete_locked(conn, req);
            } else {
                req->state = FUSE_REQ_SENT;
                list_add_tail(&conn->processing, &req->link);
                conn->nprocessing++;
                if (req->interrupted)
                    queue_interrupt_locked(conn, req);
            }
            break;
        }
        if (fd->flags & O_NONBLOCK_) {
            res = _EAGAIN;
            break;
        }
        int err = wait_for(&conn->readers, &conn->lock, &slice);
        if (err == _EINTR) {
            res = _EINTR;
            break;
        }
    }
    unlock(&conn->lock);
    return res;
}

static struct fuse_req *find_processing_locked(struct fuse_conn *conn, uint64_t unique) {
    struct fuse_req *req;
    list_for_each_entry(&conn->processing, req, link) {
        if (req->unique == unique)
            return req;
    }
    return NULL;
}

static int notify_locked(struct fuse_conn *conn, int code, const char *p, size_t len) {
    switch (code) {
        case FUSE_NOTIFY_POLL:
            return 0;
        case FUSE_NOTIFY_INVAL_INODE: {
            struct fuse_notify_inval_inode_out o;
            if (len != sizeof(o))
                return _EINVAL;
            memcpy(&o, p, sizeof(o));
            fuse_cache_inval_inode_locked(conn, o.ino);
            return 0;
        }
        case FUSE_NOTIFY_INVAL_ENTRY: {
            struct fuse_notify_inval_entry_out o;
            if (len < sizeof(o))
                return _EINVAL;
            memcpy(&o, p, sizeof(o));
            if (o.namelen > MAX_NAME || len != sizeof(o) + o.namelen + 1)
                return _EINVAL;
            fuse_cache_inval_entry_locked(conn, o.parent, p + sizeof(o), o.namelen);
            return 0;
        }
        case FUSE_NOTIFY_DELETE: {
            struct fuse_notify_delete_out o;
            if (len < sizeof(o))
                return _EINVAL;
            memcpy(&o, p, sizeof(o));
            if (o.namelen > MAX_NAME || len != sizeof(o) + o.namelen + 1)
                return _EINVAL;
            fuse_cache_inval_entry_locked(conn, o.parent, p + sizeof(o), o.namelen);
            fuse_cache_inval_inode_locked(conn, o.child);
            return 0;
        }
        default:
            return _EINVAL;
    }
}

static ssize_t fuse_dev_write(struct fd *fd, const void *buf, size_t size) {
    struct fuse_conn *conn = fd->data;
    if (conn == NULL)
        return _EPERM;
    struct fuse_out_header oh;
    if (size < sizeof(oh))
        return _EINVAL;
    memcpy(&oh, buf, sizeof(oh));
    if (oh.len != size)
        return _EINVAL;
    const char *payload = (const char *) buf + sizeof(oh);
    size_t plen = size - sizeof(oh);
    ssize_t res = (ssize_t) size;

    lock(&conn->lock);
    if (!conn->connected) {
        res = _ENOENT;
        goto out;
    }
    if (oh.unique == 0) {
        int err = notify_locked(conn, oh.error, payload, plen);
        if (err < 0)
            res = err;
        goto out;
    }
    if (oh.error > 0 || oh.error <= -512) {
        res = _EINVAL;
        goto out;
    }
    if (oh.unique & FUSE_INT_REQ_BIT_) {
        struct fuse_req *req = find_processing_locked(conn, oh.unique & ~FUSE_INT_REQ_BIT_);
        if (req == NULL) {
            res = _ENOENT;
            goto out;
        }
        if (oh.error == _ENOSYS)
            conn->no_interrupt = true;
        else if (oh.error == _EAGAIN)
            queue_interrupt_locked(conn, req);
        goto out;
    }
    struct fuse_req *req = find_processing_locked(conn, oh.unique);
    if (req == NULL) {
        res = _ENOENT;
        goto out;
    }
    list_remove(&req->link);
    conn->nprocessing--;
    if (oh.error != 0) {
        req->error = oh.error;
        if (plen != 0) {
            req->error = _EIO;
            res = _EINVAL;
        }
    } else if (plen > req->out_max || (!req->out_var && plen != req->out_max)) {
        req->error = _EIO;
        res = _EINVAL;
    } else {
        if (plen)
            memcpy(req->out, payload, plen);
        req->out_len = plen;
    }
    complete_locked(conn, req);
out:
    unlock(&conn->lock);
    // an end handler may have queued RELEASE, or a node may have been forgotten
    fuse_wake_if_needed(conn);
    return res;
}

static int fuse_dev_poll(struct fd *fd) {
    struct fuse_conn *conn = fd->data;
    if (conn == NULL)
        return POLL_ERR;
    int mask = POLL_WRITE;
    lock(&conn->lock);
    if (!conn->connected)
        mask = POLL_ERR;
    else if (!list_empty(&conn->pending) || !list_empty(&conn->interrupts) || conn->nforgets != 0)
        mask |= POLL_READ;
    unlock(&conn->lock);
    return mask;
}

static ssize_t fuse_dev_ioctl_size(int cmd) {
    if ((unsigned) cmd == FUSE_DEV_IOC_CLONE_)
        return sizeof(uint32_t);
    return -1;
}

bool fuse_dev_is(struct fd *fd) {
    return fd->ops == &fuse_dev.fd;
}

static int fuse_dev_ioctl(struct fd *fd, int cmd, void *arg) {
    if ((unsigned) cmd != FUSE_DEV_IOC_CLONE_)
        return _ENOTTY;
    uint32_t old_no;
    memcpy(&old_no, arg, sizeof(old_no));
    if (fd->data != NULL)
        return _EINVAL;
    struct fd *old = f_get_retained((fd_t) old_no);
    if (old == NULL)
        return _EINVAL;
    int err = _EINVAL;
    if (fuse_dev_is(old) && old->data != NULL)
        err = fuse_conn_bind_dev(old->data, fd);
    fd_close(old);
    return err;
}

static int fuse_dev_close(struct fd *fd) {
    struct fuse_conn *conn = fd->data;
    if (conn == NULL)
        return 0;
    lock(&conn->lock);
    for (size_t i = 0; i < conn->ndevs; i++) {
        if (conn->devs[i] == fd) {
            conn->devs[i] = conn->devs[--conn->ndevs];
            break;
        }
    }
    // The daemon is gone: fail everything in flight and refuse new requests.
    if (conn->ndevs == 0)
        fuse_conn_abort_locked(conn, _ECONNABORTED);
    unlock(&conn->lock);
    fd->data = NULL;
    fuse_conn_put(conn);
    return 0;
}

struct dev_ops fuse_dev = {
    .open = fuse_dev_open,
    .fd = {
        .read = fuse_dev_read,
        .write = fuse_dev_write,
        .poll = fuse_dev_poll,
        .ioctl_size = fuse_dev_ioctl_size,
        .ioctl = fuse_dev_ioctl,
        .close = fuse_dev_close,
    },
};

// ===== FUSE_INIT =====

static void init_end(struct fuse_conn *conn, struct fuse_req *req) {
    struct fuse_init_out *out = req->out;
    if (req->error != 0 || req->out_len < FUSE_COMPAT_INIT_OUT_SIZE || out->major != FUSE_KERNEL_VERSION) {
        if (conn->connected)
            conn->init_error = _ECONNREFUSED;
        notify(&conn->init_wait);
        return;
    }
    conn->minor = out->minor < FUSE_TERMIOS_MINOR ? out->minor : FUSE_TERMIOS_MINOR;
    uint32_t max_pages = 32;
    uint32_t max_write = 4096;
    if (req->out_len >= FUSE_COMPAT_22_INIT_OUT_SIZE) {
        conn->flags = out->flags & FUSE_OFFERED_FLAGS;
        if (conn->flags & FUSE_MAX_PAGES) {
            max_pages = out->max_pages;
            if (max_pages < 1)
                max_pages = 1;
            // 255, not Linux's 256: kernel/fs.c moves a read(2) or
            // write(2) through a host buffer of at most RW_CHUNK_ (1 MiB),
            // and a WRITE request or READ reply must fit in one call.
            if (max_pages > FUSE_MAX_PAGES_)
                max_pages = FUSE_MAX_PAGES_;
        }
        max_write = out->max_write;
        if (!(conn->flags & FUSE_BIG_WRITES) && conn->minor < 9)
            max_write = 4096;
    }
    if (max_write < 4096)
        max_write = 4096;
    if (max_write > max_pages * 4096)
        max_write = max_pages * 4096;
    conn->max_write = max_write;
    conn->max_read = max_pages * 4096;
    if (conn->opt_max_read != 0 && conn->opt_max_read < conn->max_read)
        conn->max_read = conn->opt_max_read < 4096 ? 4096 : conn->opt_max_read;
    if (conn->minor >= 23 && req->out_len >= offsetof(struct fuse_init_out, max_pages))
        conn->time_gran = out->time_gran;
    conn->initialized = true;
    notify(&conn->init_wait);
}

int fuse_conn_send_init(struct fuse_conn *conn) {
    struct fuse_init_in in = {
        .major = FUSE_KERNEL_VERSION,
        .minor = FUSE_TERMIOS_MINOR,
        .max_readahead = 128 * 1024,
        .flags = FUSE_OFFERED_FLAGS,
    };
    // Protocol 7.31 has no flags2 or reserved words in fuse_init_in.
    struct fuse_req *req = fuse_req_new(FUSE_INIT, 0, &in, offsetof(struct fuse_init_in, flags2),
            NULL, 0, NULL, 0, sizeof(struct fuse_init_out), true);
    if (req == NULL)
        return _ENOMEM;
    req->end = init_end;
    lock(&conn->lock);
    fuse_send_background_locked(conn, req);
    unlock(&conn->lock);
    return 0;
}
