// The "fuse" filesystem type: path-based fs_ops translated into FUSE
// requests. The VFS hands this file mount-relative paths; a small cache maps
// (parent node, name) to node ids with the daemon's entry and attribute
// timeouts. Lookup counts are tracked per node and returned with FORGET when
// a node leaves the cache. See docs/FUSE.md and the lock order in fs/fuse.h.
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "fs/fuse.h"
#include "fs/poll.h"

#define FUSE_SUPER_MAGIC_ 0x65735546
#define NODE_BUCKETS 1024
#define DENTRY_BUCKETS 4096
#define DENTRY_MAX 8192
#define FUSE_READDIR_SIZE 32768
#define UTIME_NOW_ ((1l << 30) - 1l)
#define UTIME_OMIT_ ((1l << 30) - 2l)

struct fuse_node {
    uint64_t nodeid;
    uint64_t generation;
    uint64_t nlookup;
    unsigned refs;
    struct fuse_attr attr;
    uint64_t attr_expire;
    bool have_attr;
    // A write that clears the set-user-ID bits and a chmod under way at the
    // same moment are two requests of which the daemon may see either first:
    // whichever ends last puts the chmod's mode right (set_mode, kill_priv).
    unsigned modes_set, privs_killed;
    mode_t_ mode_set;
    int flock_state; // >0: shared holders, -1: exclusive
    struct fuse_node *hnext;
};

struct fuse_dentry {
    uint64_t parent;
    struct fuse_node *node; // NULL: cached negative entry
    uint64_t expire;
    struct fuse_dentry *hnext;
    struct list lru;
    char name[];
};

struct fuse_cache {
    struct fuse_node *nodes[NODE_BUCKETS];
    struct fuse_dentry *dentries[DENTRY_BUCKETS];
    struct list lru;
    size_t ndentries;
    struct fuse_node *root;
};

struct fuse_file {
    struct fuse_node *node;
    uint64_t fh;
    int flags;
    uint32_t open_flags;
    bool opened;
    bool is_dir;
    int flock_held;
    char *path;
    // directory stream: the last READDIR reply and the position in it
    char *dbuf;
    size_t dlen, dpos, prev_dpos;
    uint64_t cookie, prev_cookie;
    bool dir_eof;
};

static const struct fd_ops fuse_fdops;

// ===== cache =====

static unsigned node_hash(uint64_t nodeid) {
    return (unsigned) ((nodeid * 0x9e3779b97f4a7c15ULL) >> 40) % NODE_BUCKETS;
}

static unsigned dentry_hash(uint64_t parent, const char *name, size_t len) {
    uint64_t h = 1469598103934665603ULL ^ (parent * 0x9e3779b97f4a7c15ULL);
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char) name[i];
        h *= 1099511628211ULL;
    }
    return (unsigned) (h % DENTRY_BUCKETS);
}

static uint64_t expire_from(uint64_t valid, uint32_t nsec) {
    uint64_t now = fuse_now_ns();
    if (valid > 100ULL * 365 * 24 * 3600)
        return UINT64_MAX;
    return now + valid * 1000000000ULL + nsec;
}

static struct fuse_node *node_find_locked(struct fuse_cache *c, uint64_t nodeid) {
    for (struct fuse_node *n = c->nodes[node_hash(nodeid)]; n != NULL; n = n->hnext)
        if (n->nodeid == nodeid)
            return n;
    return NULL;
}

// Returns the node with a reference held.
static struct fuse_node *node_get_locked(struct fuse_cache *c, uint64_t nodeid, uint64_t generation) {
    struct fuse_node *n = node_find_locked(c, nodeid);
    if (n == NULL) {
        n = calloc(1, sizeof(*n));
        if (n == NULL)
            return NULL;
        n->nodeid = nodeid;
        unsigned h = node_hash(nodeid);
        n->hnext = c->nodes[h];
        c->nodes[h] = n;
    }
    n->generation = generation;
    n->refs++;
    return n;
}

static void node_put_locked(struct fuse_conn *conn, struct fuse_node *n) {
    if (n == NULL || --n->refs != 0 || n == conn->cache->root)
        return;
    struct fuse_node **pp = &conn->cache->nodes[node_hash(n->nodeid)];
    while (*pp != n)
        pp = &(*pp)->hnext;
    *pp = n->hnext;
    fuse_queue_forget_locked(conn, n->nodeid, n->nlookup);
    free(n);
}

static void node_put(struct fuse_conn *conn, struct fuse_node *n) {
    if (n == NULL)
        return;
    lock(&conn->lock);
    node_put_locked(conn, n);
    bool wake = conn->wake_pollers;
    unlock(&conn->lock);
    if (wake)
        fuse_wake_pollers(conn);
}

static void node_set_attr_locked(struct fuse_node *n, const struct fuse_attr *a, uint64_t valid, uint32_t nsec) {
    if (n->have_attr && (n->attr.mode & S_IFMT) != (a->mode & S_IFMT)) {
        // Same node id, different file type: keep the old type so that
        // cached path decisions stay consistent; the attributes are stale.
        n->attr_expire = 0;
        return;
    }
    n->attr = *a;
    n->have_attr = true;
    n->attr_expire = expire_from(valid, nsec);
}

static struct fuse_dentry *dentry_find_locked(struct fuse_cache *c, uint64_t parent, const char *name, size_t len) {
    for (struct fuse_dentry *d = c->dentries[dentry_hash(parent, name, len)]; d != NULL; d = d->hnext)
        if (d->parent == parent && strlen(d->name) == len && memcmp(d->name, name, len) == 0)
            return d;
    return NULL;
}

static void dentry_drop_locked(struct fuse_conn *conn, struct fuse_dentry *d) {
    struct fuse_cache *c = conn->cache;
    struct fuse_dentry **pp = &c->dentries[dentry_hash(d->parent, d->name, strlen(d->name))];
    while (*pp != d)
        pp = &(*pp)->hnext;
    *pp = d->hnext;
    list_remove(&d->lru);
    c->ndentries--;
    struct fuse_node *n = d->node;
    free(d);
    node_put_locked(conn, n);
}

static void dentry_drop_name_locked(struct fuse_conn *conn, uint64_t parent, const char *name) {
    struct fuse_dentry *d = dentry_find_locked(conn->cache, parent, name, strlen(name));
    if (d != NULL) {
        if (d->node != NULL)
            d->node->attr_expire = 0;
        dentry_drop_locked(conn, d);
    }
}

// Takes over one reference to node (which may be NULL for a negative entry).
static void dentry_set_locked(struct fuse_conn *conn, uint64_t parent, const char *name,
        struct fuse_node *node, uint64_t expire) {
    struct fuse_cache *c = conn->cache;
    size_t len = strlen(name);
    struct fuse_dentry *d = dentry_find_locked(c, parent, name, len);
    if (d != NULL) {
        struct fuse_node *old = d->node;
        d->node = node;
        d->expire = expire;
        list_remove(&d->lru);
        list_add(&c->lru, &d->lru);
        node_put_locked(conn, old);
        return;
    }
    d = malloc(sizeof(*d) + len + 1);
    if (d == NULL) {
        node_put_locked(conn, node);
        return;
    }
    d->parent = parent;
    d->node = node;
    d->expire = expire;
    memcpy(d->name, name, len + 1);
    unsigned h = dentry_hash(parent, name, len);
    d->hnext = c->dentries[h];
    c->dentries[h] = d;
    list_add(&c->lru, &d->lru);
    c->ndentries++;
    while (c->ndentries > DENTRY_MAX) {
        struct fuse_dentry *victim = list_entry(c->lru.prev, struct fuse_dentry, lru);
        dentry_drop_locked(conn, victim);
    }
}

void fuse_cache_inval_inode_locked(struct fuse_conn *conn, uint64_t nodeid) {
    if (conn->cache == NULL)
        return;
    struct fuse_node *n = node_find_locked(conn->cache, nodeid);
    if (n != NULL)
        n->attr_expire = 0;
}

void fuse_cache_inval_entry_locked(struct fuse_conn *conn, uint64_t parent, const char *name, size_t namelen) {
    if (conn->cache == NULL)
        return;
    struct fuse_dentry *d = dentry_find_locked(conn->cache, parent, name, namelen);
    if (d != NULL)
        dentry_drop_locked(conn, d);
    fuse_cache_inval_inode_locked(conn, parent);
}

void fuse_cache_free(struct fuse_conn *conn) {
    struct fuse_cache *c = conn->cache;
    if (c == NULL)
        return;
    for (unsigned i = 0; i < DENTRY_BUCKETS; i++) {
        struct fuse_dentry *d = c->dentries[i];
        while (d != NULL) {
            struct fuse_dentry *next = d->hnext;
            free(d);
            d = next;
        }
    }
    for (unsigned i = 0; i < NODE_BUCKETS; i++) {
        struct fuse_node *n = c->nodes[i];
        while (n != NULL) {
            struct fuse_node *next = n->hnext;
            free(n);
            n = next;
        }
    }
    free(c);
    conn->cache = NULL;
}

// Processes an entry reply for parent/name. Returns the node with a
// reference held, NULL for a negative reply, or an error pointer.
static struct fuse_node *process_entry_locked(struct fuse_conn *conn, uint64_t parent,
        const char *name, const struct fuse_entry_out *e) {
    if (e->nodeid == 0) {
        if (e->entry_valid != 0 || e->entry_valid_nsec != 0)
            dentry_set_locked(conn, parent, name, NULL, expire_from(e->entry_valid, e->entry_valid_nsec));
        return NULL;
    }
    if (e->nodeid == FUSE_ROOT_ID)
        return ERR_PTR(_EIO);
    struct fuse_node *n = node_get_locked(conn->cache, e->nodeid, e->generation);
    if (n == NULL) {
        fuse_queue_forget_locked(conn, e->nodeid, 1);
        return ERR_PTR(_ENOMEM);
    }
    n->nlookup++;
    node_set_attr_locked(n, &e->attr, e->attr_valid, e->attr_valid_nsec);
    n->refs++;
    dentry_set_locked(conn, parent, name, n, expire_from(e->entry_valid, e->entry_valid_nsec));
    return n;
}

// ===== helpers =====

static struct fuse_conn *mount_conn(struct mount *mount) {
    return mount->data;
}

// Linux refuses access to a mount without allow_other from processes whose
// credentials differ from the mounting user's.
static int check_allow(struct fuse_conn *conn) {
    if (conn->allow_other || current == NULL)
        return 0;
    if (current->uid == conn->user_id && current->euid == conn->user_id &&
            current->suid == conn->user_id && current->gid == conn->group_id &&
            current->egid == conn->group_id && current->sgid == conn->group_id)
        return 0;
    return _EACCES;
}

static void fill_stat(struct fuse_conn *conn, const struct fuse_attr *a, struct statbuf *st) {
    *st = (struct statbuf) {
        .dev = conn->dev,
        .inode = a->ino,
        .mode = a->mode,
        .nlink = a->nlink,
        .uid = a->uid,
        .gid = a->gid,
        .rdev = a->rdev,
        .size = a->size,
        .blksize = a->blksize ? a->blksize : 4096,
        .blocks = a->blocks,
        .atime = (dword_t) a->atime,
        .atime_nsec = a->atimensec,
        .mtime = (dword_t) a->mtime,
        .mtime_nsec = a->mtimensec,
        .ctime = (dword_t) a->ctime,
        .ctime_nsec = a->ctimensec,
    };
}

static int simple_request(struct fuse_conn *conn, uint32_t opcode, uint64_t nodeid,
        const void *a1, size_t l1, const void *a2, size_t l2, const void *a3, size_t l3,
        void *out, size_t out_max, bool out_var, size_t *out_len) {
    struct fuse_req *req = fuse_req_new(opcode, nodeid, a1, l1, a2, l2, a3, l3, out_max, out_var);
    if (req == NULL)
        return _ENOMEM;
    int err = fuse_send_wait(conn, &req, true);
    if (req != NULL) {
        if (err == 0 && out != NULL) {
            memcpy(out, req->out, req->out_len);
            if (out_len)
                *out_len = req->out_len;
        }
        fuse_req_free(req);
    }
    return err;
}

static int getattr_node(struct fuse_conn *conn, struct fuse_node *n, struct fuse_file *ff,
        struct statbuf *st, bool force) {
    lock(&conn->lock);
    if (!force && n->have_attr && fuse_now_ns() < n->attr_expire) {
        fill_stat(conn, &n->attr, st);
        unlock(&conn->lock);
        return 0;
    }
    unlock(&conn->lock);
    struct fuse_getattr_in in = {};
    if (ff != NULL && ff->opened && !ff->is_dir) {
        in.getattr_flags = FUSE_GETATTR_FH;
        in.fh = ff->fh;
    }
    struct fuse_attr_out out;
    int err = simple_request(conn, FUSE_GETATTR, n->nodeid, &in, sizeof(in), NULL, 0, NULL, 0,
            &out, sizeof(out), false, NULL);
    if (err < 0)
        return err;
    lock(&conn->lock);
    node_set_attr_locked(n, &out.attr, out.attr_valid, out.attr_valid_nsec);
    fill_stat(conn, &out.attr, st);
    unlock(&conn->lock);
    return 0;
}

// Node type without contacting the daemon when known: a node id never
// changes type.
static int node_type(struct fuse_conn *conn, struct fuse_node *n, mode_t_ *type) {
    lock(&conn->lock);
    bool have = n->have_attr;
    mode_t_ mode = n->attr.mode;
    unlock(&conn->lock);
    if (!have) {
        struct statbuf st;
        int err = getattr_node(conn, n, NULL, &st, true);
        if (err < 0)
            return err;
        mode = st.mode;
    }
    *type = mode & S_IFMT;
    return 0;
}

static int lookup_child(struct fuse_conn *conn, struct fuse_node *parent, const char *name,
        struct fuse_node **out) {
    size_t len = strlen(name);
    if (len > NAME_MAX)
        return _ENAMETOOLONG;
    lock(&conn->lock);
    struct fuse_dentry *d = dentry_find_locked(conn->cache, parent->nodeid, name, len);
    if (d != NULL && fuse_now_ns() < d->expire) {
        list_remove(&d->lru);
        list_add(&conn->cache->lru, &d->lru);
        if (d->node == NULL) {
            unlock(&conn->lock);
            return _ENOENT;
        }
        d->node->refs++;
        *out = d->node;
        unlock(&conn->lock);
        return 0;
    }
    unlock(&conn->lock);

    struct fuse_req *req = fuse_req_new(FUSE_LOOKUP, parent->nodeid, name, len + 1, NULL, 0, NULL, 0,
            sizeof(struct fuse_entry_out), false);
    if (req == NULL)
        return _ENOMEM;
    int err = fuse_send_wait(conn, &req, true);
    if (req == NULL)
        return err;
    if (err == 0) {
        lock(&conn->lock);
        struct fuse_node *n = process_entry_locked(conn, parent->nodeid, name, req->out);
        unlock(&conn->lock);
        if (IS_ERR(n))
            err = (int) PTR_ERR(n);
        else if (n == NULL)
            err = _ENOENT;
        else
            *out = n;
    } else if (err == _ENOENT) {
        lock(&conn->lock);
        dentry_drop_name_locked(conn, parent->nodeid, name);
        unlock(&conn->lock);
    }
    fuse_req_free(req);
    return err;
}

static struct fuse_node *root_get(struct fuse_conn *conn) {
    lock(&conn->lock);
    struct fuse_node *root = conn->cache->root;
    root->refs++;
    unlock(&conn->lock);
    return root;
}

// Resolves a mount-relative normalized path ("" is the root).
static int resolve(struct fuse_conn *conn, const char *path, struct fuse_node **out) {
    struct fuse_node *cur = root_get(conn);
    const char *p = path;
    char name[MAX_NAME + 1];
    while (*p == '/') {
        p++;
        const char *end = strchr(p, '/');
        size_t len = end ? (size_t) (end - p) : strlen(p);
        if (len == 0)
            continue;
        if (len > NAME_MAX) {
            node_put(conn, cur);
            return _ENAMETOOLONG;
        }
        memcpy(name, p, len);
        name[len] = '\0';
        struct fuse_node *next;
        int err = lookup_child(conn, cur, name, &next);
        node_put(conn, cur);
        if (err < 0)
            return err;
        cur = next;
        p += len;
    }
    *out = cur;
    return 0;
}

// Splits path into its parent node and last component.
static int resolve_parent(struct fuse_conn *conn, const char *path, struct fuse_node **parent, char *name) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return _EBUSY; // the mount root itself
    size_t len = strlen(slash + 1);
    if (len > NAME_MAX)
        return _ENAMETOOLONG;
    memcpy(name, slash + 1, len + 1);
    char ppath[MAX_PATH];
    size_t plen = (size_t) (slash - path);
    memcpy(ppath, path, plen);
    ppath[plen] = '\0';
    return resolve(conn, ppath, parent);
}

static void inval_attr(struct fuse_conn *conn, struct fuse_node *n) {
    if (n == NULL)
        return;
    lock(&conn->lock);
    n->attr_expire = 0;
    unlock(&conn->lock);
}

// Sends a request that creates parent/name and returns an entry reply.
static int entry_request(struct fuse_conn *conn, uint32_t opcode, struct fuse_node *parent,
        const char *name, const void *a1, size_t l1, const void *a2, size_t l2,
        const void *a3, size_t l3, uint64_t nodeid, struct fuse_node **out) {
    struct fuse_req *req = fuse_req_new(opcode, nodeid, a1, l1, a2, l2, a3, l3,
            sizeof(struct fuse_entry_out), false);
    if (req == NULL)
        return _ENOMEM;
    int err = fuse_send_wait(conn, &req, true);
    if (req == NULL)
        return err;
    if (err == 0) {
        lock(&conn->lock);
        parent->attr_expire = 0;
        struct fuse_node *n = process_entry_locked(conn, parent->nodeid, name, req->out);
        unlock(&conn->lock);
        if (IS_ERR(n))
            err = (int) PTR_ERR(n);
        else if (n == NULL)
            err = _EIO;
        else if (out != NULL)
            *out = n;
        else
            node_put(conn, n);
    }
    fuse_req_free(req);
    return err;
}

static mode_t_ current_umask(void) {
    if (current == NULL || current->fs == NULL)
        return 022;
    return current->fs->umask;
}

// ===== file handles =====

static void release_end(struct fuse_conn *conn, struct fuse_req *req) {
    // The request kept the node so that FORGET follows RELEASE, as in Linux.
    node_put_locked(conn, (struct fuse_node *) (uintptr_t) req->end_arg[0]);
}

static struct fuse_req *release_req(struct fuse_file *ff) {
    struct fuse_release_in in = {
        .fh = ff->fh,
        .flags = (uint32_t) ff->flags,
    };
    struct fuse_req *req = fuse_req_new(ff->is_dir ? FUSE_RELEASEDIR : FUSE_RELEASE,
            ff->node->nodeid, &in, sizeof(in), NULL, 0, NULL, 0, 0, false);
    if (req != NULL) {
        req->end = release_end;
        req->end_arg[0] = (uintptr_t) ff->node;
    }
    return req;
}

static void flush_end(struct fuse_conn *conn, struct fuse_req *req) {
    if (req->error == _ENOSYS)
        conn->no_flush = true;
    struct fuse_req *rel = (struct fuse_req *) (uintptr_t) req->end_arg[1];
    if (rel != NULL)
        fuse_send_background_locked(conn, rel);
    else
        node_put_locked(conn, (struct fuse_node *) (uintptr_t) req->end_arg[0]);
}

static void flock_release_locked(struct fuse_conn *conn, struct fuse_file *ff) {
    if (ff->flock_held == 0)
        return;
    if (ff->flock_held < 0)
        ff->node->flock_state = 0;
    else
        ff->node->flock_state--;
    ff->flock_held = 0;
    notify(&conn->flock_wait);
}

static int fuse_close(struct fd *fd) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return 0;
    fd->fs_data = NULL;
    struct fuse_conn *conn = mount_conn(fd->mount);
    int err = 0;

    lock(&conn->lock);
    flock_release_locked(conn, ff);
    bool connected = conn->connected;
    bool may_block = fuse_may_block_locked(conn);
    bool want_flush = ff->opened && !ff->is_dir && !conn->no_flush;
    unlock(&conn->lock);

    if (!ff->opened || !connected) {
        node_put(conn, ff->node);
        goto out;
    }
    struct fuse_req *rel = release_req(ff);
    if (rel == NULL) {
        node_put(conn, ff->node);
        goto out;
    }
    if (!want_flush) {
        fuse_send_background(conn, rel);
        goto out;
    }
    struct fuse_flush_in in = {
        .fh = ff->fh,
        .lock_owner = (uint64_t) (uintptr_t) fd,
    };
    struct fuse_req *flush = fuse_req_new(FUSE_FLUSH, ff->node->nodeid, &in, sizeof(in),
            NULL, 0, NULL, 0, 0, false);
    if (flush == NULL) {
        fuse_send_background(conn, rel);
        goto out;
    }
    flush->end = flush_end;
    flush->end_arg[0] = (uintptr_t) ff->node;
    flush->end_arg[1] = (uintptr_t) rel;
    if (may_block) {
        // close(2) reports the daemon's FLUSH result, as on Linux.
        err = fuse_send_wait(conn, &flush, true);
        if (flush != NULL) {
            if (flush->unique == 0) {
                // Never queued (signal or lost connection before sending):
                // run the end handler, which still sends RELEASE.
                flush->error = err;
                lock(&conn->lock);
                flush_end(conn, flush);
                unlock(&conn->lock);
                fuse_wake_pollers(conn);
            }
            fuse_req_free(flush);
        }
        if (err == _ENOSYS || err == _ENOTCONN || err == _ECONNABORTED)
            err = 0;
    } else {
        // The closing thread may hold locks the daemon needs (it may be the
        // daemon itself): send FLUSH and RELEASE without waiting.
        fuse_send_background(conn, flush);
    }
out:
    free(ff->path);
    free(ff->dbuf);
    free(ff);
    return err;
}

static int open_handle(struct fuse_conn *conn, struct fuse_file *ff, int flags) {
    struct fuse_open_in in = {
        .flags = (uint32_t) (flags & ~(O_CREAT_ | O_EXCL_ | O_NOCTTY_ | O_CLOEXEC_)),
    };
    if (!(conn->flags & FUSE_ATOMIC_O_TRUNC))
        in.flags &= ~O_TRUNC_;
    struct fuse_open_out out;
    int err = simple_request(conn, ff->is_dir ? FUSE_OPENDIR : FUSE_OPEN, ff->node->nodeid,
            &in, sizeof(in), NULL, 0, NULL, 0, &out, sizeof(out), false, NULL);
    if (err < 0)
        return err;
    ff->fh = out.fh;
    ff->open_flags = out.open_flags;
    ff->opened = true;
    return 0;
}

static int setattr_request(struct fuse_conn *conn, struct fuse_node *n, struct fuse_setattr_in *in) {
    struct fuse_attr_out out;
    int err = simple_request(conn, FUSE_SETATTR, n->nodeid, in, sizeof(*in), NULL, 0, NULL, 0,
            &out, sizeof(out), false, NULL);
    lock(&conn->lock);
    if (err == 0)
        node_set_attr_locked(n, &out.attr, out.attr_valid, out.attr_valid_nsec);
    else
        n->attr_expire = 0;
    unlock(&conn->lock);
    return err;
}

static int create_file(struct fuse_conn *conn, struct fuse_node *parent, const char *name,
        int flags, int mode, struct fuse_file *ff) {
    size_t len = strlen(name);
    mode_t_ fmode = S_IFREG | (mode & 07777);
    lock(&conn->lock);
    bool no_create = conn->no_create;
    unlock(&conn->lock);
    if (!no_create) {
        struct fuse_create_in in = {
            .flags = (uint32_t) (flags & ~(O_NOCTTY_ | O_CLOEXEC_)),
            .mode = fmode,
            .umask = current_umask(),
        };
        struct fuse_req *req = fuse_req_new(FUSE_CREATE, parent->nodeid, &in, sizeof(in),
                name, len + 1, NULL, 0, sizeof(struct fuse_entry_out) + sizeof(struct fuse_open_out), false);
        if (req == NULL)
            return _ENOMEM;
        int err = fuse_send_wait(conn, &req, true);
        if (req == NULL)
            return err;
        if (err == 0) {
            struct fuse_entry_out *e = req->out;
            struct fuse_open_out *o = (void *) (e + 1);
            lock(&conn->lock);
            parent->attr_expire = 0;
            struct fuse_node *n = process_entry_locked(conn, parent->nodeid, name, e);
            unlock(&conn->lock);
            if (IS_ERR(n) || n == NULL) {
                err = IS_ERR(n) ? (int) PTR_ERR(n) : _EIO;
                // The daemon opened a handle for a node we cannot use.
                struct fuse_release_in rin = {.fh = o->fh};
                struct fuse_req *rel = fuse_req_new(FUSE_RELEASE, e->nodeid, &rin, sizeof(rin),
                        NULL, 0, NULL, 0, 0, false);
                if (rel != NULL)
                    fuse_send_background(conn, rel);
            } else {
                ff->node = n;
                ff->fh = o->fh;
                ff->open_flags = o->open_flags;
                ff->opened = true;
            }
            fuse_req_free(req);
            return err;
        }
        fuse_req_free(req);
        if (err != _ENOSYS)
            return err;
        lock(&conn->lock);
        conn->no_create = true;
        unlock(&conn->lock);
    }
    // Daemons without CREATE: MKNOD, then OPEN.
    struct fuse_mknod_in in = {.mode = fmode, .rdev = 0, .umask = current_umask()};
    struct fuse_node *n;
    int err = entry_request(conn, FUSE_MKNOD, parent, name, &in, sizeof(in), name, len + 1,
            NULL, 0, parent->nodeid, &n);
    if (err < 0)
        return err;
    ff->node = n;
    return open_handle(conn, ff, flags & ~O_TRUNC_);
}

static struct fd *fuse_open(struct mount *mount, const char *path, int flags, int mode) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return ERR_PTR(err);
    struct fuse_file *ff = calloc(1, sizeof(*ff));
    if (ff == NULL)
        return ERR_PTR(_ENOMEM);
    ff->flags = flags;
    ff->path = strdup(path);
    if (ff->path == NULL) {
        err = _ENOMEM;
        goto fail;
    }

    bool created = false;
    if ((flags & O_CREAT_) && path[0] != '\0') {
        struct fuse_node *parent;
        char name[MAX_NAME + 1];
        err = resolve_parent(conn, path, &parent, name);
        if (err < 0)
            goto fail;
        err = lookup_child(conn, parent, name, &ff->node);
        if (err == 0 && (flags & O_EXCL_)) {
            err = _EEXIST;
        } else if (err == _ENOENT) {
            err = create_file(conn, parent, name, flags, mode, ff);
            created = err == 0;
        }
        node_put(conn, parent);
        if (err < 0)
            goto fail;
    } else {
        err = resolve(conn, path, &ff->node);
        if (err < 0)
            goto fail;
    }

    if (!created) {
        mode_t_ type;
        err = node_type(conn, ff->node, &type);
        if (err < 0)
            goto fail;
        ff->is_dir = S_ISDIR(type);
        if (!(flags & O_PATH_) && (S_ISREG(type) || S_ISDIR(type))) {
            if (ff->is_dir && (flags & O_ACCMODE_) != O_RDONLY_) {
                err = _EISDIR;
                goto fail;
            }
            err = open_handle(conn, ff, flags);
            if (err < 0)
                goto fail;
            if ((flags & O_TRUNC_) && !ff->is_dir && (flags & O_ACCMODE_) != O_RDONLY_) {
                if (!(conn->flags & FUSE_ATOMIC_O_TRUNC)) {
                    struct fuse_setattr_in in = {
                        .valid = FATTR_SIZE | FATTR_FH,
                        .fh = ff->fh,
                        .size = 0,
                    };
                    err = setattr_request(conn, ff->node, &in);
                    if (err < 0)
                        goto fail_release;
                } else {
                    inval_attr(conn, ff->node);
                }
            }
        }
    }

    struct fd *fd = fd_create(&fuse_fdops);
    if (fd == NULL) {
        err = _ENOMEM;
        goto fail_release;
    }
    fd->fs_data = ff;
    return fd;

fail_release:
    if (ff->opened) {
        struct fuse_req *rel = release_req(ff);
        if (rel != NULL) {
            fuse_send_background(conn, rel);
            ff->node = NULL; // the RELEASE request now holds the node
        }
    }
fail:
    node_put(conn, ff->node);
    free(ff->path);
    free(ff);
    return ERR_PTR(err);
}

// ===== fd operations =====

static struct fuse_conn *fd_conn(struct fd *fd) {
    return mount_conn(fd->mount);
}

static ssize_t fuse_pread(struct fd *fd, void *buf, size_t size, off_t off) {
    struct fuse_file *ff = fd->fs_data;
    struct fuse_conn *conn = fd_conn(fd);
    if (ff == NULL || !ff->opened || ff->is_dir)
        return ff && ff->is_dir ? _EISDIR : _EBADF;
    if (off < 0)
        return _EINVAL;
    size_t done = 0;
    while (done < size) {
        size_t chunk = size - done;
        if (chunk > conn->max_read)
            chunk = conn->max_read;
        struct fuse_read_in in = {
            .fh = ff->fh,
            .offset = (uint64_t) off + done,
            .size = (uint32_t) chunk,
            .flags = (uint32_t) ff->flags,
        };
        struct fuse_req *req = fuse_req_new(FUSE_READ, ff->node->nodeid, &in, sizeof(in),
                NULL, 0, NULL, 0, chunk, true);
        if (req == NULL)
            return done ? (ssize_t) done : _ENOMEM;
        int err = fuse_send_wait(conn, &req, true);
        if (req == NULL || err < 0) {
            fuse_req_free(req);
            return done ? (ssize_t) done : err;
        }
        size_t got = req->out_len;
        memcpy((char *) buf + done, req->out, got);
        fuse_req_free(req);
        done += got;
        if (got < chunk)
            break;
    }
    return (ssize_t) done;
}

static ssize_t fuse_pwrite(struct fd *fd, const void *buf, size_t size, off_t off) {
    struct fuse_file *ff = fd->fs_data;
    struct fuse_conn *conn = fd_conn(fd);
    if (ff == NULL || !ff->opened || ff->is_dir)
        return _EBADF;
    if (off < 0)
        return _EINVAL;
    size_t done = 0;
    int err = 0;
    while (done < size) {
        size_t chunk = size - done;
        if (chunk > conn->max_write)
            chunk = conn->max_write;
        struct fuse_write_in in = {
            .fh = ff->fh,
            .offset = (uint64_t) off + done,
            .size = (uint32_t) chunk,
            .flags = (uint32_t) ff->flags,
        };
        struct fuse_write_out out;
        err = simple_request(conn, FUSE_WRITE, ff->node->nodeid, &in, sizeof(in),
                (const char *) buf + done, chunk, NULL, 0, &out, sizeof(out), false, NULL);
        if (err < 0)
            break;
        if (out.size > chunk) {
            err = _EIO;
            break;
        }
        done += out.size;
        if (out.size < chunk)
            break;
    }
    inval_attr(conn, ff->node);
    if (done == 0 && err < 0)
        return err;
    return (ssize_t) done;
}

static int file_size(struct fd *fd, off_t_ *size, bool force) {
    struct fuse_file *ff = fd->fs_data;
    struct statbuf st;
    int err = getattr_node(fd_conn(fd), ff->node, ff, &st, force);
    if (err < 0)
        return err;
    *size = (off_t_) st.size;
    return 0;
}

static ssize_t fuse_read(struct fd *fd, void *buf, size_t size) {
    lock(&fd->lock);
    ssize_t n = fuse_pread(fd, buf, size, (off_t) fd->offset);
    if (n > 0)
        fd->offset += (unsigned long) n;
    unlock(&fd->lock);
    return n;
}

static ssize_t fuse_write(struct fd *fd, const void *buf, size_t size) {
    lock(&fd->lock);
    off_t_ off = (off_t_) fd->offset;
    if (fd->flags & O_APPEND_) {
        int err = file_size(fd, &off, true);
        if (err < 0) {
            unlock(&fd->lock);
            return err;
        }
    }
    ssize_t n = fuse_pwrite(fd, buf, size, (off_t) off);
    if (n > 0)
        fd->offset = (unsigned long) (off + n);
    unlock(&fd->lock);
    return n;
}

static void dir_reset(struct fuse_file *ff, uint64_t cookie) {
    free(ff->dbuf);
    ff->dbuf = NULL;
    ff->dlen = ff->dpos = ff->prev_dpos = 0;
    ff->cookie = ff->prev_cookie = cookie;
    ff->dir_eof = false;
}

static off_t_ fuse_lseek(struct fd *fd, off_t_ off, int whence) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    if (ff->is_dir) {
        // The lseek system calls hold fd->lock here, which keeps dir_reset
        // apart from fuse_readdir.
        if (whence == LSEEK_CUR)
            off += (off_t_) fd->offset;
        else if (whence != LSEEK_SET)
            return _EINVAL;
        if (off < 0)
            return _EINVAL;
        fd->offset = (unsigned long) off;
        if ((uint64_t) off != ff->cookie)
            dir_reset(ff, (uint64_t) off);
        return off;
    }
    off_t_ base;
    switch (whence) {
        case LSEEK_SET: base = 0; break;
        case LSEEK_CUR: base = (off_t_) fd->offset; break;
        case LSEEK_END: {
            int err = file_size(fd, &base, false);
            if (err < 0)
                return err;
            break;
        }
        case 3: case 4: { // SEEK_DATA, SEEK_HOLE: the file has no holes
            off_t_ size;
            int err = file_size(fd, &size, false);
            if (err < 0)
                return err;
            if (off < 0 || off >= size)
                return _ENXIO;
            fd->offset = (unsigned long) (whence == 3 ? off : size);
            return (off_t_) fd->offset;
        }
        default:
            return _EINVAL;
    }
    off_t_ res;
    if (__builtin_add_overflow(base, off, &res) || res < 0)
        return _EINVAL;
    fd->offset = (unsigned long) res;
    return res;
}

static int fuse_readdir_locked(struct fd *fd, struct dir_entry *entry) {
    struct fuse_file *ff = fd->fs_data;
    struct fuse_conn *conn = fd_conn(fd);
    if (ff == NULL || !ff->is_dir || !ff->opened)
        return _ENOTDIR;
    for (;;) {
        if (ff->dpos + FUSE_NAME_OFFSET <= ff->dlen) {
            struct fuse_dirent de;
            memcpy(&de, ff->dbuf + ff->dpos, FUSE_NAME_OFFSET);
            size_t reclen = FUSE_DIRENT_SIZE(&de);
            if (de.namelen == 0 || de.namelen > NAME_MAX || ff->dpos + FUSE_NAME_OFFSET + de.namelen > ff->dlen)
                return _EIO;
            const char *name = ff->dbuf + ff->dpos + FUSE_NAME_OFFSET;
            if (memchr(name, '/', de.namelen) != NULL)
                return _EIO;
            entry->inode = de.ino;
            entry->type = (byte_t) de.type;
            memcpy(entry->name, name, de.namelen);
            entry->name[de.namelen] = '\0';
            ff->prev_dpos = ff->dpos;
            ff->prev_cookie = ff->cookie;
            ff->dpos += reclen;
            ff->cookie = de.off;
            fd->offset = (unsigned long) de.off;
            return 1;
        }
        if (ff->dir_eof)
            return 0;
        size_t size = conn->max_read < FUSE_READDIR_SIZE ? conn->max_read : FUSE_READDIR_SIZE;
        struct fuse_read_in in = {
            .fh = ff->fh,
            .offset = ff->cookie,
            .size = (uint32_t) size,
            .flags = (uint32_t) ff->flags,
        };
        struct fuse_req *req = fuse_req_new(FUSE_READDIR, ff->node->nodeid, &in, sizeof(in),
                NULL, 0, NULL, 0, size, true);
        if (req == NULL)
            return _ENOMEM;
        int err = fuse_send_wait(conn, &req, true);
        if (req == NULL || err < 0) {
            fuse_req_free(req);
            return err;
        }
        free(ff->dbuf);
        ff->dbuf = req->out;
        ff->dlen = req->out_len;
        req->out = NULL;
        fuse_req_free(req);
        ff->dpos = ff->prev_dpos = 0;
        ff->prev_cookie = ff->cookie;
        if (ff->dlen == 0)
            ff->dir_eof = true;
    }
}

// Threads sharing a directory descriptor share its buffer: replacing or
// freeing ff->dbuf happens under fd->lock (sys_lseek holds it around
// fuse_lseek), so one thread never reads or frees the buffer another has
// freed. The lock is held while the daemon answers a READDIR, as fuse_read
// holds it for a READ.
static int fuse_readdir(struct fd *fd, struct dir_entry *entry) {
    lock(&fd->lock);
    int res = fuse_readdir_locked(fd, entry);
    unlock(&fd->lock);
    return res;
}

static void fuse_seekdir(struct fd *fd, unsigned long ptr) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL || !ff->is_dir)
        return;
    lock(&fd->lock);
    if (ptr == ff->cookie) {
        // nothing to do
    } else if (ptr == ff->prev_cookie && ff->dbuf != NULL) {
        // getdents stepping back over the entry that did not fit
        ff->dpos = ff->prev_dpos;
        ff->cookie = ff->prev_cookie;
    } else {
        dir_reset(ff, ptr);
    }
    unlock(&fd->lock);
}

static int fuse_fsync(struct fd *fd) {
    struct fuse_file *ff = fd->fs_data;
    struct fuse_conn *conn = fd_conn(fd);
    if (ff == NULL || !ff->opened)
        return 0;
    lock(&conn->lock);
    bool skip = ff->is_dir ? conn->no_fsyncdir : conn->no_fsync;
    unlock(&conn->lock);
    if (skip)
        return 0;
    struct fuse_fsync_in in = {.fh = ff->fh};
    int err = simple_request(conn, ff->is_dir ? FUSE_FSYNCDIR : FUSE_FSYNC, ff->node->nodeid,
            &in, sizeof(in), NULL, 0, NULL, 0, NULL, 0, false, NULL);
    if (err == _ENOSYS) {
        lock(&conn->lock);
        if (ff->is_dir)
            conn->no_fsyncdir = true;
        else
            conn->no_fsync = true;
        unlock(&conn->lock);
        err = 0;
    }
    return err;
}

static int fuse_poll(struct fd *fd) {
    (void) fd;
    return POLL_READ | POLL_WRITE;
}

// No page cache: private mappings are filled with READ requests at mmap
// time. Shared writable mappings are refused.
static int fuse_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages,
        off_t offset, int prot, int flags) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL || !ff->opened || ff->is_dir)
        return _ENODEV;
    if ((flags & MMAP_SHARED) && (prot & P_WRITE))
        return _ENODEV;
    size_t len = (size_t) pages * PAGE_SIZE;
    void *memory = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return _ENOMEM;
    // The caller holds mem->lock for writing. A daemon thread that shares
    // this address space needs it to run guest code, so release it while
    // the daemon serves the reads.
    bool was_hole = pt_is_hole(mem, start, pages);
    write_wrunlock(&mem->lock);
    ssize_t n = fuse_pread(fd, memory, len, offset);
    write_wrlock(&mem->lock);
    if (n < 0) {
        munmap(memory, len);
        return (int) n;
    }
    if (was_hole && !pt_is_hole(mem, start, pages)) {
        // another thread mapped this range while the lock was released
        munmap(memory, len);
        return _ENOMEM;
    }
    return pt_map(mem, start, pages, memory, 0, (unsigned) prot);
}

static const struct fd_ops fuse_fdops = {
    .read = fuse_read,
    .write = fuse_write,
    .pread = fuse_pread,
    .pwrite = fuse_pwrite,
    .lseek = fuse_lseek,
    .readdir = fuse_readdir,
    .seekdir = fuse_seekdir,
    .mmap = fuse_mmap,
    .poll = fuse_poll,
    .fsync = fuse_fsync,
    .close = fuse_close,
};

// ===== fs operations =====

static int fuse_stat(struct mount *mount, const char *path, struct statbuf *st) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *n;
    err = resolve(conn, path, &n);
    if (err < 0)
        return err;
    err = getattr_node(conn, n, NULL, st, false);
    node_put(conn, n);
    return err;
}

static int fuse_fstat(struct fd *fd, struct statbuf *st) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    struct fuse_conn *conn = fd_conn(fd);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    return getattr_node(conn, ff->node, ff, st, false);
}

static int fuse_getpath(struct fd *fd, char *buf) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    strcpy(buf, ff->path);
    return 0;
}

static ssize_t fuse_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *n;
    err = resolve(conn, path, &n);
    if (err < 0)
        return err;
    mode_t_ type;
    err = node_type(conn, n, &type);
    if (err == 0 && !S_ISLNK(type))
        err = _EINVAL;
    if (err < 0) {
        node_put(conn, n);
        return err;
    }
    struct fuse_req *req = fuse_req_new(FUSE_READLINK, n->nodeid, NULL, 0, NULL, 0, NULL, 0, MAX_PATH, true);
    node_put(conn, n);
    if (req == NULL)
        return _ENOMEM;
    err = fuse_send_wait(conn, &req, true);
    if (req == NULL)
        return err;
    ssize_t res = err;
    if (err == 0) {
        size_t len = req->out_len;
        if (len > 0 && ((char *) req->out)[len - 1] == '\0')
            len = strnlen(req->out, len);
        if (len > bufsize)
            len = bufsize;
        memcpy(buf, req->out, len);
        res = (ssize_t) len;
    }
    fuse_req_free(req);
    return res;
}

static int name_op(struct mount *mount, const char *path, uint32_t opcode) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *parent;
    char name[MAX_NAME + 1];
    err = resolve_parent(conn, path, &parent, name);
    if (err < 0)
        return err;
    err = simple_request(conn, opcode, parent->nodeid, name, strlen(name) + 1, NULL, 0, NULL, 0,
            NULL, 0, false, NULL);
    if (err == 0) {
        lock(&conn->lock);
        parent->attr_expire = 0;
        dentry_drop_name_locked(conn, parent->nodeid, name);
        unlock(&conn->lock);
    }
    node_put(conn, parent);
    return err;
}

static int fuse_unlink(struct mount *mount, const char *path) {
    return name_op(mount, path, FUSE_UNLINK);
}

static int fuse_rmdir(struct mount *mount, const char *path) {
    return name_op(mount, path, FUSE_RMDIR);
}

static int fuse_rename(struct mount *mount, const char *src, const char *dst) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *sp, *dp;
    char sname[MAX_NAME + 1], dname[MAX_NAME + 1];
    err = resolve_parent(conn, src, &sp, sname);
    if (err < 0)
        return err;
    err = resolve_parent(conn, dst, &dp, dname);
    if (err < 0) {
        node_put(conn, sp);
        return err;
    }
    struct fuse_rename_in in = {.newdir = dp->nodeid};
    err = simple_request(conn, FUSE_RENAME, sp->nodeid, &in, sizeof(in), sname, strlen(sname) + 1,
            dname, strlen(dname) + 1, NULL, 0, false, NULL);
    if (err == 0) {
        lock(&conn->lock);
        sp->attr_expire = 0;
        dp->attr_expire = 0;
        dentry_drop_name_locked(conn, sp->nodeid, sname);
        dentry_drop_name_locked(conn, dp->nodeid, dname);
        unlock(&conn->lock);
    }
    node_put(conn, sp);
    node_put(conn, dp);
    return err;
}

static int fuse_link(struct mount *mount, const char *src, const char *dst) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *old;
    err = resolve(conn, src, &old);
    if (err < 0)
        return err;
    struct fuse_node *parent;
    char name[MAX_NAME + 1];
    err = resolve_parent(conn, dst, &parent, name);
    if (err < 0) {
        node_put(conn, old);
        return err;
    }
    struct fuse_link_in in = {.oldnodeid = old->nodeid};
    err = entry_request(conn, FUSE_LINK, parent, name, &in, sizeof(in), name, strlen(name) + 1,
            NULL, 0, parent->nodeid, NULL);
    inval_attr(conn, old);
    node_put(conn, old);
    node_put(conn, parent);
    return err;
}

static int fuse_symlink(struct mount *mount, const char *target, const char *link) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *parent;
    char name[MAX_NAME + 1];
    err = resolve_parent(conn, link, &parent, name);
    if (err < 0)
        return err;
    err = entry_request(conn, FUSE_SYMLINK, parent, name, name, strlen(name) + 1,
            target, strlen(target) + 1, NULL, 0, parent->nodeid, NULL);
    node_put(conn, parent);
    return err;
}

static int fuse_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *parent;
    char name[MAX_NAME + 1];
    err = resolve_parent(conn, path, &parent, name);
    if (err < 0)
        return err;
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    struct fuse_mknod_in in = {.mode = mode, .rdev = dev, .umask = current_umask()};
    err = entry_request(conn, FUSE_MKNOD, parent, name, &in, sizeof(in), name, strlen(name) + 1,
            NULL, 0, parent->nodeid, NULL);
    node_put(conn, parent);
    return err;
}

static int fuse_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *parent;
    char name[MAX_NAME + 1];
    err = resolve_parent(conn, path, &parent, name);
    if (err < 0)
        return err;
    struct fuse_mkdir_in in = {.mode = mode & 07777, .umask = current_umask()};
    err = entry_request(conn, FUSE_MKDIR, parent, name, &in, sizeof(in), name, strlen(name) + 1,
            NULL, 0, parent->nodeid, NULL);
    node_put(conn, parent);
    return err;
}

static int attr_to_setattr(struct fuse_node *n, struct attr attr, struct fuse_setattr_in *in) {
    switch (attr.type) {
        case attr_uid:
            in->valid |= FATTR_UID;
            in->uid = attr.uid;
            break;
        case attr_gid:
            in->valid |= FATTR_GID;
            in->gid = attr.gid;
            break;
        case attr_mode:
            in->valid |= FATTR_MODE;
            in->mode = (attr.mode & 07777) | (n->have_attr ? (n->attr.mode & S_IFMT) : 0);
            break;
        case attr_size:
            if (attr.size < 0)
                return _EINVAL;
            in->valid |= FATTR_SIZE;
            in->size = (uint64_t) attr.size;
            break;
        default:
            return _EINVAL;
    }
    return 0;
}

static int set_mode(struct fuse_conn *conn, struct fuse_node *n, struct fuse_setattr_in *in, mode_t_ mode) {
    bool again, counted = false; // once, or this and kill_priv would never end
    int err;
    do {
        lock(&conn->lock);
        unsigned killed = n->privs_killed;
        unlock(&conn->lock);
        err = setattr_request(conn, n, in);
        lock(&conn->lock);
        if (err == 0 && !counted) {
            n->modes_set++;
            n->mode_set = mode;
            counted = true;
        }
        again = err == 0 && killed != n->privs_killed;
        unlock(&conn->lock);
    } while (again);
    return err;
}

static int kill_priv(struct fuse_conn *conn, struct fuse_node *n, struct fuse_setattr_in *in) {
    lock(&conn->lock);
    unsigned set = n->modes_set;
    unlock(&conn->lock);
    struct statbuf stat;
    int err = getattr_node(conn, n, NULL, &stat, true);
    if (err < 0 || setattr_chown_mode(stat.mode) == stat.mode)
        return err;
    in->valid |= FATTR_MODE;
    in->mode = setattr_chown_mode(stat.mode);
    bool again;
    do {
        err = setattr_request(conn, n, in);
        lock(&conn->lock);
        n->privs_killed++;
        again = err == 0 && set != n->modes_set;
        set = n->modes_set;
        if (again)
            in->mode = (n->mode_set & 07777) | (stat.mode & S_IFMT);
        unlock(&conn->lock);
    } while (again);
    return err;
}

// in: what is asked for besides the attribute (the open file).
static int node_setattr(struct fuse_conn *conn, struct fuse_node *n, struct attr attr, struct fuse_setattr_in *in) {
    if (attr.type == attr_kill_priv)
        return kill_priv(conn, n, in);
    lock(&conn->lock);
    int err = attr_to_setattr(n, attr, in);
    unlock(&conn->lock);
    if (err < 0)
        return err;
    return attr.type == attr_mode ? set_mode(conn, n, in, attr.mode) : setattr_request(conn, n, in);
}

static int fuse_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_node *n;
    err = resolve(conn, path, &n);
    if (err < 0)
        return err;
    struct fuse_setattr_in in = {};
    err = node_setattr(conn, n, attr, &in);
    node_put(conn, n);
    return err;
}

static int fuse_fsetattr(struct fd *fd, struct attr attr) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    struct fuse_conn *conn = fd_conn(fd);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_setattr_in in = {};
    if (ff->opened && !ff->is_dir) {
        in.valid |= FATTR_FH;
        in.fh = ff->fh;
    }
    return node_setattr(conn, ff->node, attr, &in);
}

static void utime_to_setattr(struct timespec atime, struct timespec mtime, struct fuse_setattr_in *in) {
    if (atime.tv_nsec == UTIME_NOW_) {
        in->valid |= FATTR_ATIME | FATTR_ATIME_NOW;
    } else if (atime.tv_nsec != UTIME_OMIT_) {
        in->valid |= FATTR_ATIME;
        in->atime = (uint64_t) atime.tv_sec;
        in->atimensec = (uint32_t) atime.tv_nsec;
    }
    if (mtime.tv_nsec == UTIME_NOW_) {
        in->valid |= FATTR_MTIME | FATTR_MTIME_NOW;
    } else if (mtime.tv_nsec != UTIME_OMIT_) {
        in->valid |= FATTR_MTIME;
        in->mtime = (uint64_t) mtime.tv_sec;
        in->mtimensec = (uint32_t) mtime.tv_nsec;
    }
}

static int fuse_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_setattr_in in = {};
    utime_to_setattr(atime, mtime, &in);
    struct fuse_node *n;
    err = resolve(conn, path, &n);
    if (err < 0)
        return err;
    if (in.valid != 0)
        err = setattr_request(conn, n, &in);
    node_put(conn, n);
    return err;
}

static int fuse_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    struct fuse_conn *conn = fd_conn(fd);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_setattr_in in = {};
    utime_to_setattr(atime, mtime, &in);
    return in.valid != 0 ? setattr_request(conn, ff->node, &in) : 0;
}

// ===== extended attributes =====
//
// Passed on to the daemon, whatever the name. As in Linux, one that does not
// know a request (ENOSYS) is not asked again, and the calls answer ENOTSUP.

// name is the attribute the call is about, NULL for all of them.
static int xattr_node(struct mount *mount, const char *path, struct fd *fd, const char *name, bool write,
        struct fuse_node **n) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    if (fd == NULL) {
        err = resolve(conn, path, n);
        struct statbuf stat;
        if (err < 0 || name == NULL)
            return err;
        err = getattr_node(conn, *n, NULL, &stat, false);
        if (err == 0)
            err = xattr_check(stat.mode, stat.uid, stat.gid, name, write);
        if (err < 0)
            node_put(conn, *n);
        return err;
    }
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    lock(&conn->lock);
    ff->node->refs++;
    unlock(&conn->lock);
    *n = ff->node;
    return 0;
}

static int xattr_result(struct fuse_conn *conn, int err, bool *missing) {
    if (err != _ENOSYS)
        return err;
    lock(&conn->lock);
    *missing = true;
    unlock(&conn->lock);
    return _ENOTSUP;
}

static bool xattr_missing(struct fuse_conn *conn, bool *missing) {
    lock(&conn->lock);
    bool res = *missing;
    unlock(&conn->lock);
    return res;
}

// GETXATTR, or LISTXATTR without a name. With size 0 the reply is the length
// alone.
static ssize_t xattr_read(struct mount *mount, const char *path, struct fd *fd, const char *name, char *buf,
        size_t size) {
    struct fuse_conn *conn = mount_conn(mount);
    bool *missing = name != NULL ? &conn->no_getxattr : &conn->no_listxattr;
    if (xattr_missing(conn, missing))
        return _ENOTSUP;
    struct fuse_node *n;
    int err = xattr_node(mount, path, fd, name, false, &n);
    if (err < 0)
        return err;
    struct fuse_getxattr_in in = {.size = (uint32_t) size};
    struct fuse_getxattr_out length = {0};
    size_t got = 0;
    err = simple_request(conn, name != NULL ? FUSE_GETXATTR : FUSE_LISTXATTR, n->nodeid, &in, sizeof(in),
            name, name != NULL ? strlen(name) + 1 : 0, NULL, 0,
            size == 0 ? (void *) &length : buf, size == 0 ? sizeof(length) : size, size != 0, &got);
    node_put(conn, n);
    if (err < 0)
        return xattr_result(conn, err, missing);
    if (size == 0)
        return length.size < XATTR_SIZE_MAX_ ? length.size : XATTR_SIZE_MAX_;
    return (ssize_t) got;
}

static ssize_t fuse_getxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, void *value,
        size_t size) {
    return xattr_read(mount, path, fd, name, value, size);
}

static ssize_t fuse_listxattr(struct mount *mount, const char *path, struct fd *fd, char *list, size_t size) {
    ssize_t res = xattr_read(mount, path, fd, NULL, list, size);
    // Programs step through the list by its zero bytes: each name has one,
    // and none is empty.
    if (res > 0 && size != 0) {
        for (ssize_t at = 0; at < res;) {
            size_t length = strnlen(list + at, res - at);
            if (length == 0 || length == (size_t) (res - at))
                return _EIO;
            at += (ssize_t) length + 1;
        }
    }
    return res;
}

static int fuse_setxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, const void *value,
        size_t size, int flags) {
    struct fuse_conn *conn = mount_conn(mount);
    if (xattr_missing(conn, &conn->no_setxattr))
        return _ENOTSUP;
    struct fuse_node *n;
    int err = xattr_node(mount, path, fd, name, true, &n);
    if (err < 0)
        return err;
    // The short form: FUSE_SETXATTR_EXT is not offered in INIT.
    struct fuse_setxattr_in in = {.size = (uint32_t) size, .flags = (uint32_t) flags};
    err = simple_request(conn, FUSE_SETXATTR, n->nodeid, &in, FUSE_COMPAT_SETXATTR_IN_SIZE,
            name, strlen(name) + 1, value, size, NULL, 0, false, NULL);
    inval_attr(conn, n); // the change time
    node_put(conn, n);
    return xattr_result(conn, err, &conn->no_setxattr);
}

static int fuse_removexattr(struct mount *mount, const char *path, struct fd *fd, const char *name) {
    struct fuse_conn *conn = mount_conn(mount);
    if (xattr_missing(conn, &conn->no_removexattr))
        return _ENOTSUP;
    struct fuse_node *n;
    int err = xattr_node(mount, path, fd, name, true, &n);
    if (err < 0)
        return err;
    err = simple_request(conn, FUSE_REMOVEXATTR, n->nodeid, name, strlen(name) + 1, NULL, 0, NULL, 0,
            NULL, 0, false, NULL);
    inval_attr(conn, n);
    node_put(conn, n);
    return xattr_result(conn, err, &conn->no_removexattr);
}

static int fuse_statfs(struct mount *mount, struct statfsbuf *st) {
    struct fuse_conn *conn = mount_conn(mount);
    int err = check_allow(conn);
    if (err < 0)
        return err;
    struct fuse_statfs_out out;
    err = simple_request(conn, FUSE_STATFS, FUSE_ROOT_ID, NULL, 0, NULL, 0, NULL, 0,
            &out, sizeof(out), false, NULL);
    if (err < 0)
        return err;
    st->type = FUSE_SUPER_MAGIC_;
    st->bsize = out.st.bsize;
    st->blocks = out.st.blocks;
    st->bfree = out.st.bfree;
    st->bavail = out.st.bavail;
    st->files = out.st.files;
    st->ffree = out.st.ffree;
    st->fsid = (uint64_t) conn->id;
    st->namelen = out.st.namelen;
    st->frsize = out.st.frsize ? out.st.frsize : out.st.bsize;
    return 0;
}

// flock(2) is local to this kernel, as on Linux when the daemon does not
// implement FUSE_FLOCK_LOCKS.
#define LOCK_SH_ 1
#define LOCK_EX_ 2
#define LOCK_NB_ 4
#define LOCK_UN_ 8
static int fuse_flock(struct fd *fd, int op) {
    struct fuse_file *ff = fd->fs_data;
    if (ff == NULL)
        return _EBADF;
    struct fuse_conn *conn = fd_conn(fd);
    int kind = op & (LOCK_SH_ | LOCK_EX_ | LOCK_UN_);
    if (kind != LOCK_SH_ && kind != LOCK_EX_ && kind != LOCK_UN_)
        return _EINVAL;
    struct timespec slice = {1, 0};
    int err = 0;
    lock(&conn->lock);
    if ((kind == LOCK_SH_ && ff->flock_held > 0) || (kind == LOCK_EX_ && ff->flock_held < 0))
        goto out;
    flock_release_locked(conn, ff);
    if (kind == LOCK_UN_)
        goto out;
    for (;;) {
        struct fuse_node *n = ff->node;
        bool conflict = kind == LOCK_SH_ ? n->flock_state < 0 : n->flock_state != 0;
        if (!conflict) {
            if (kind == LOCK_SH_) {
                n->flock_state++;
                ff->flock_held = 1;
            } else {
                n->flock_state = -1;
                ff->flock_held = -1;
            }
            break;
        }
        if (op & LOCK_NB_) {
            err = _EAGAIN;
            break;
        }
        int w = wait_for(&conn->flock_wait, &conn->lock, &slice);
        if (w == _EINTR) {
            err = _EINTR;
            break;
        }
    }
out:
    unlock(&conn->lock);
    return err;
}

// ===== mount =====

static int parse_u32(const char *s, size_t len, int base, uint32_t *out) {
    if (len == 0 || len > 20)
        return _EINVAL;
    char buf[24];
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *end;
    unsigned long v = strtoul(buf, &end, base);
    if (*end != '\0' || v > UINT32_MAX)
        return _EINVAL;
    *out = (uint32_t) v;
    return 0;
}

static int parse_options(struct fuse_conn *conn, const char *info, int *fd_no) {
    bool have_fd = false, have_rootmode = false, have_uid = false, have_gid = false;
    const char *p = info ? info : "";
    while (*p != '\0') {
        size_t len = strcspn(p, ",");
        const char *eq = memchr(p, '=', len);
        size_t klen = eq ? (size_t) (eq - p) : len;
        const char *v = eq ? eq + 1 : NULL;
        size_t vlen = eq ? len - klen - 1 : 0;
        uint32_t u;
#define KEY(k) (klen == strlen(k) && memcmp(p, k, klen) == 0)
        if (KEY("fd") && v) {
            if (parse_u32(v, vlen, 10, &u) < 0) return _EINVAL;
            *fd_no = (int) u;
            have_fd = true;
        } else if (KEY("rootmode") && v) {
            if (parse_u32(v, vlen, 8, &u) < 0) return _EINVAL;
            conn->rootmode = u;
            have_rootmode = true;
        } else if (KEY("user_id") && v) {
            if (parse_u32(v, vlen, 10, &conn->user_id) < 0) return _EINVAL;
            have_uid = true;
        } else if (KEY("group_id") && v) {
            if (parse_u32(v, vlen, 10, &conn->group_id) < 0) return _EINVAL;
            have_gid = true;
        } else if (KEY("max_read") && v) {
            if (parse_u32(v, vlen, 10, &conn->opt_max_read) < 0) return _EINVAL;
        } else if (KEY("blksize") && v) {
            if (parse_u32(v, vlen, 10, &u) < 0) return _EINVAL;
        } else if (KEY("default_permissions") && !v) {
            conn->default_permissions = true;
        } else if (KEY("allow_other") && !v) {
            conn->allow_other = true;
        } else if (len != 0) {
            return _EINVAL;
        }
#undef KEY
        p += len;
        if (*p == ',')
            p++;
    }
    if (!have_fd || !have_rootmode || !have_uid || !have_gid)
        return _EINVAL;
    return 0;
}

// Called under mounts_lock. The descriptor table lock is only tried: a
// thread closing a file holds its table lock and then takes mounts_lock.
static int bind_device(struct fuse_conn *conn, int fd_no) {
    struct fdtable *table = current ? current->files : NULL;
    if (table == NULL)
        return _EBADF;
    for (int tries = 0; tries < 200; tries++) {
        if (trylock(&table->lock) == 0) {
            struct fd *fd = fdtable_get(table, fd_no);
            int err;
            if (fd == NULL)
                err = _EBADF;
            else if (!fuse_dev_is(fd) || fd->data != NULL)
                err = _EINVAL;
            else
                err = fuse_conn_bind_dev(conn, fd);
            unlock(&table->lock);
            return err;
        }
        struct timespec pause = {0, 500000};
        nanosleep(&pause, NULL);
    }
    return _EBUSY;
}

static int fuse_mount(struct mount *mount) {
    // As on Linux, mount(2) of a FUSE file system needs privilege. libfuse
    // answers EPERM by running the setuid fusermount3, which mounts as root.
    if (!superuser())
        return _EPERM;
    struct fuse_conn *conn = fuse_conn_new();
    if (conn == NULL)
        return _ENOMEM;
    conn->cache = calloc(1, sizeof(struct fuse_cache));
    struct fuse_node *root = calloc(1, sizeof(struct fuse_node));
    if (conn->cache == NULL || root == NULL) {
        free(root);
        fuse_conn_put(conn);
        return _ENOMEM;
    }
    list_init(&conn->cache->lru);
    root->nodeid = FUSE_ROOT_ID;
    root->refs = 1;
    conn->cache->root = root;
    conn->cache->nodes[node_hash(FUSE_ROOT_ID)] = root;

    int fd_no = -1;
    int err = parse_options(conn, mount->info, &fd_no);
    if (err == 0 && !S_ISDIR(conn->rootmode))
        err = _EINVAL;
    // The daemon says who owns a file and what its mode is. One that is not
    // root's gives no one ids and no devices, whatever the mount asked for.
    if (conn->user_id != 0)
        mount->flags |= MS_NOSUID_ | MS_NODEV_;
    if (err == 0)
        err = bind_device(conn, fd_no);
    if (err < 0) {
        fuse_conn_put(conn);
        return err;
    }
    const char *timeout = getenv("ISH_FUSE_REQUEST_TIMEOUT");
    if (timeout != NULL && atoi(timeout) > 0)
        conn->timeout_ns = (uint64_t) atoi(timeout) * 1000000000ULL;
    err = fuse_conn_send_init(conn);
    if (err < 0) {
        lock(&conn->lock);
        fuse_conn_abort_locked(conn, _ECONNABORTED);
        unlock(&conn->lock);
        fuse_conn_put(conn);
        return err;
    }
    mount->data = conn;
    return 0;
}

static int fuse_umount(struct mount *mount) {
    struct fuse_conn *conn = mount_conn(mount);
    if (conn == NULL)
        return 0;
    // As in Linux for non-block FUSE mounts: no DESTROY, the connection is
    // aborted and the daemon's next read returns ENODEV.
    lock(&conn->lock);
    fuse_conn_abort_locked(conn, _ECONNABORTED);
    unlock(&conn->lock);
    mount->data = NULL;
    fuse_conn_put(conn);
    return 0;
}

// /proc/PID/mountinfo: the device number without asking the daemon.
static dev_t_ fuse_mount_dev(struct mount *mount) {
    struct fuse_conn *conn = mount_conn(mount);
    return conn != NULL ? conn->dev : 0;
}

const struct fs_ops fusefs = {
    .name = "fuse",
    .magic = FUSE_SUPER_MAGIC_,
    .mount = fuse_mount,
    .umount = fuse_umount,
    .dev = fuse_mount_dev,
    .statfs = fuse_statfs,
    .open = fuse_open,
    .readlink = fuse_readlink,
    .link = fuse_link,
    .unlink = fuse_unlink,
    .rmdir = fuse_rmdir,
    .rename = fuse_rename,
    .symlink = fuse_symlink,
    .mknod = fuse_mknod,
    .mkdir = fuse_mkdir,
    .close = fuse_close,
    .stat = fuse_stat,
    .fstat = fuse_fstat,
    .setattr = fuse_setattr,
    .fsetattr = fuse_fsetattr,
    .utime = fuse_utime,
    .futime = fuse_futime,
    .getxattr = fuse_getxattr,
    .setxattr = fuse_setxattr,
    .listxattr = fuse_listxattr,
    .removexattr = fuse_removexattr,
    .getpath = fuse_getpath,
    .flock = fuse_flock,
};
