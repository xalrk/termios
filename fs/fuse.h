#ifndef FS_FUSE_H
#define FS_FUSE_H

// Kernel side of FUSE: the /dev/fuse character device (fs/fuse_dev.c) and the
// "fuse" filesystem type (fs/fuse.c). See docs/FUSE.md.
//
// Lock order (outermost first):
//   mounts_lock -> fdtable lock (trylock only) -> fuse_conn.lock
//   fd table lock / mem->lock (write) -> fuse_conn.lock      (close, munmap)
//   poll->lock -> fuse_conn.lock                              (device poll)
//   fuse_conn.lock -> task sighand->lock, task waiting_cond_lock (wait_for)
// fuse_conn.lock is never held while a guest thread waits for the daemon:
// waits use wait_for(), which releases it. poll_wakeup() is never called
// with fuse_conn.lock held. No path takes mounts_lock, an inode lock or a
// fd lock while holding fuse_conn.lock.

#include <stdbool.h>
#include <stdint.h>
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/fuse_kernel.h"
#include "util/list.h"
#include "util/sync.h"

// Protocol minor version advertised in FUSE_INIT.
#define FUSE_TERMIOS_MINOR 31

#define FUSE_MISC_MAJOR 10
#define FUSE_DEV_MINOR 229

// Linux encodes this ioctl as _IOR(229, 0, uint32_t); spelled out because the
// Darwin _IOR macro uses a different direction encoding.
#define FUSE_DEV_IOC_CLONE_ 0x8004e500
// Reply bit marking a reply to an INTERRUPT request (Linux fs/fuse/dev.c).
#define FUSE_INT_REQ_BIT_ 1ULL

extern struct dev_ops fuse_dev;
extern const struct fs_ops fusefs;

struct fuse_conn;
struct fuse_req;
typedef void (*fuse_end_fn)(struct fuse_conn *conn, struct fuse_req *req);

enum fuse_req_state {
    FUSE_REQ_NEW,
    FUSE_REQ_PENDING,    // queued, not yet read by the daemon
    FUSE_REQ_SENT,       // read by the daemon, waiting for its reply
    FUSE_REQ_DONE,
};

struct fuse_req {
    struct list link;       // conn->pending or conn->processing
    struct list intr_link;  // conn->interrupts while an INTERRUPT is queued
    uint64_t unique;
    uint32_t opcode;
    uint64_t nodeid;
    void *in;               // fuse_in_header followed by the arguments
    size_t in_len;
    void *out;              // reply payload, owned by the request
    size_t out_max;
    size_t out_len;
    bool out_var;           // a shorter reply is valid
    int error;              // 0 or a negative errno
    enum fuse_req_state state;
    bool background;        // nobody waits; freed on completion
    bool abandoned;         // waiter left after a fatal signal; freed on completion
    bool interrupted;
    bool intr_queued;
    bool no_reply;          // FORGET and friends
    cond_t cond;
    fuse_end_fn end;        // called under conn->lock when the request ends
    uint64_t end_arg[3];
    uint64_t start_ns;
};

struct fuse_forget_ent {
    uint64_t nodeid;
    uint64_t nlookup;
};

struct fuse_cache;

#define FUSE_MAX_READER_CTX 8

struct fuse_conn {
    lock_t lock;
    cond_t readers;         // daemon threads blocked in read(2)
    cond_t space;           // requesters waiting for queue space
    cond_t init_wait;       // requesters waiting for the INIT reply
    cond_t flock_wait;      // local flock(2) waiters
    unsigned refs;

    bool connected;
    bool initialized;
    int init_error;
    int id;
    dev_t_ dev;

    uint64_t next_unique;
    struct list pending;
    struct list processing;
    struct list interrupts;
    unsigned npending;
    unsigned max_pending;
    unsigned nprocessing;
    struct fuse_forget_ent *forgets;
    size_t nforgets, forgets_cap;
    int forget_batch;

    // negotiated in FUSE_INIT
    uint32_t minor;
    uint32_t flags;
    uint32_t max_write;
    uint32_t max_read;
    uint32_t time_gran;
    bool no_interrupt, no_flush, no_fsync, no_fsyncdir, no_create;
    bool no_open, no_opendir;
    bool no_getxattr, no_setxattr, no_listxattr, no_removexattr;

    // mount options
    uint32_t user_id, group_id;
    mode_t_ rootmode;
    bool allow_other, default_permissions;
    uint32_t opt_max_read;
    uint64_t timeout_ns;    // 0: no request timeout

    // daemon contexts that have read from the device, used to avoid
    // synchronous waits that the daemon itself would have to satisfy
    struct {
        void *group;
        void *mem;
    } readers_ctx[FUSE_MAX_READER_CTX];
    unsigned nreaders_ctx;
    bool readers_ctx_overflow;

    // device descriptors bound to this connection (FUSE_DEV_IOC_CLONE adds more)
    struct fd **devs;
    size_t ndevs, devs_cap;

    struct fuse_cache *cache;

    // set when work was queued for the daemon; see fuse_wake_if_needed
    bool wake_pollers;

    // statistics, for /proc-free diagnostics in tests
    uint64_t nrequests, ninterrupts, nforgets_sent;
};

uint64_t fuse_now_ns(void);

// Connection lifetime (fuse_dev.c)
struct fuse_conn *fuse_conn_new(void);
void fuse_conn_get_locked(struct fuse_conn *conn);
void fuse_conn_put(struct fuse_conn *conn);
// Fails every queued and in-flight request with err and refuses new ones.
void fuse_conn_abort_locked(struct fuse_conn *conn, int err);
int fuse_conn_bind_dev(struct fuse_conn *conn, struct fd *dev);
bool fuse_dev_is(struct fd *fd);
// Queues FUSE_INIT; requests wait for its reply.
int fuse_conn_send_init(struct fuse_conn *conn);

// Requests (fuse_dev.c)
struct fuse_req *fuse_req_new(uint32_t opcode, uint64_t nodeid,
        const void *a1, size_t l1, const void *a2, size_t l2,
        const void *a3, size_t l3, size_t out_max, bool out_var);
void fuse_req_free(struct fuse_req *req);
// Queues req and waits for its reply. Returns 0 or a negative errno. On
// return *reqp is the caller's to free, or NULL when the request was handed
// to the connection after a fatal signal (its end handler still runs).
int fuse_send_wait(struct fuse_conn *conn, struct fuse_req **reqp, bool interruptible);
// Queues req without waiting. Ownership passes to the connection.
void fuse_send_background_locked(struct fuse_conn *conn, struct fuse_req *req);
void fuse_send_background(struct fuse_conn *conn, struct fuse_req *req);
void fuse_queue_forget_locked(struct fuse_conn *conn, uint64_t nodeid, uint64_t nlookup);
// Whether the current thread may block until the daemon replies while it
// holds locks the daemon might need (false for the daemon's own threads).
bool fuse_may_block_locked(struct fuse_conn *conn);
// Wakes poll(2)/epoll waiters on every device bound to conn. Never call with
// conn->lock held.
void fuse_wake_pollers(struct fuse_conn *conn);
// Wakes pollers if work was queued under the lock since the last wake.
void fuse_wake_if_needed(struct fuse_conn *conn);

// Called by the device under conn->lock (fuse.c)
void fuse_cache_inval_inode_locked(struct fuse_conn *conn, uint64_t nodeid);
void fuse_cache_inval_entry_locked(struct fuse_conn *conn, uint64_t parent, const char *name, size_t namelen);
void fuse_cache_free(struct fuse_conn *conn);

#endif
