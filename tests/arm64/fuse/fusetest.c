// FUSE protocol test daemon and client, written against the raw kernel
// protocol (no libfuse). The same static binary runs natively on Linux and in
// the guest, so the expectations themselves are checked against a real kernel.
//
//   fusetest all <mnt-a> <mnt-b>   mount two daemons, run every check, unmount
//   fusetest bench <mnt> [n]       round-trip and throughput measurements
//   fusetest hello                 prints "exec-ok" (used by the exec check)
//   fusetest seq|seqw|opbench ...  measurements on any mounted filesystem
//   fusetest races <mnt> <mnt-2>   concurrent use of one descriptor (clone-race,
//                                  readdir-race); run under AddressSanitizer
//
// Output lines: "ok <name>", "FAIL <name>: <detail>", "info <name>: <text>".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include "../../../fs/fuse_kernel.h"

#define BIG_SIZE (4u << 20)
#define MAX_NODES 8192
#define MAX_DENTS 8192
#define BUFSZ ((1u << 20) + 8192)

// ===================== daemon =====================

struct node {
    bool live;
    uint64_t gen;
    uint32_t mode, uid, gid, rdev, nlink;
    uint64_t nlookup;
    unsigned opens;
    char *data;
    size_t size, cap;
    char *link;
    struct timespec atime, mtime, ctime;
    int special; // 1 slow, 2 eio, 3 stats, 4 nocache
};

struct dent {
    bool used;
    uint64_t parent, child;
    char name[256];
};

struct parked {
    bool used;
    uint64_t unique;
    time_t deadline;
    int fd; // the descriptor the request was read from
};

static struct {
    pthread_mutex_t lock;
    int fd;
    uint32_t minor;
    struct node nodes[MAX_NODES];
    struct dent dents[MAX_DENTS];
    struct parked parked[64];
    uint64_t early_intr[64];
    unsigned nearly;
    unsigned long long ops[64];
    unsigned long long lookups, forgets, forgotten, interrupts, entry_replies;
    int live;
} D = {.lock = PTHREAD_MUTEX_INITIALIZER};

// Extended attributes of the first daemon; the other knows no request for
// them (ENOSYS).
static struct attribute {
    char *name; // NULL: free
    uint64_t node, gen;
    char *value;
    size_t size;
} attributes[64];
static bool knows_xattrs;

static bool use_clone;
static unsigned long long clone_reads;

// Replies go to the descriptor the request was read from (a cloned one
// keeps its own queue of requests on Linux).
static __thread int tfd = -1;

static void reply_iov(uint64_t unique, int err, struct iovec *iov, int n) {
    struct fuse_out_header h = {.unique = unique, .error = err};
    struct iovec v[4];
    v[0] = (struct iovec) {&h, sizeof(h)};
    size_t len = sizeof(h);
    for (int i = 0; i < n; i++) {
        v[i + 1] = iov[i];
        len += iov[i].iov_len;
    }
    h.len = (uint32_t) len;
    ssize_t w = writev(tfd >= 0 ? tfd : D.fd, v, n + 1);
    if (w < 0)
        fprintf(stderr, "fusetest daemon: reply write: %s\n", strerror(errno));
}

static void reply(uint64_t unique, int err, const void *data, size_t len) {
    struct iovec v = {(void *) data, len};
    reply_iov(unique, err, &v, len ? 1 : 0);
}

static uint64_t node_new(uint32_t mode) {
    for (uint64_t i = 2; i < MAX_NODES; i++) {
        if (!D.nodes[i].live) {
            struct node *n = &D.nodes[i];
            uint64_t gen = n->gen + 1;
            memset(n, 0, sizeof(*n));
            n->gen = gen;
            n->live = true;
            n->mode = mode;
            n->nlink = S_ISDIR(mode) ? 2 : 1;
            clock_gettime(CLOCK_REALTIME, &n->mtime);
            n->atime = n->ctime = n->mtime;
            D.live++;
            return i;
        }
    }
    return 0;
}

static void node_maybe_free(uint64_t id) {
    struct node *n = &D.nodes[id];
    if (id == FUSE_ROOT_ID || !n->live || n->nlink > 0 || n->nlookup > 0 || n->opens > 0)
        return;
    free(n->data);
    free(n->link);
    n->data = n->link = NULL;
    n->live = false;
    D.live--;
}

static struct dent *dent_find(uint64_t parent, const char *name) {
    for (int i = 0; i < MAX_DENTS; i++)
        if (D.dents[i].used && D.dents[i].parent == parent && strcmp(D.dents[i].name, name) == 0)
            return &D.dents[i];
    return NULL;
}

static int dent_add(uint64_t parent, const char *name, uint64_t child) {
    for (int i = 0; i < MAX_DENTS; i++) {
        if (!D.dents[i].used) {
            D.dents[i].used = true;
            D.dents[i].parent = parent;
            D.dents[i].child = child;
            snprintf(D.dents[i].name, sizeof(D.dents[i].name), "%s", name);
            return 0;
        }
    }
    return -ENOSPC;
}

static bool dir_empty(uint64_t dir) {
    for (int i = 0; i < MAX_DENTS; i++)
        if (D.dents[i].used && D.dents[i].parent == dir)
            return false;
    return true;
}

static void stats_text(char *buf, size_t cap) {
    int n = snprintf(buf, cap, "live=%d lookups=%llu forgets=%llu forgotten=%llu interrupts=%llu entries=%llu clonereads=%llu ops=",
            D.live, D.lookups, D.forgets, D.forgotten, D.interrupts, D.entry_replies,
            __atomic_load_n(&clone_reads, __ATOMIC_RELAXED));
    for (int i = 0; i < 64 && n > 0 && (size_t) n < cap; i++)
        if (D.ops[i])
            n += snprintf(buf + n, cap - (size_t) n, "%d:%llu,", i, D.ops[i]);
    if (n > 0 && (size_t) n < cap - 1)
        snprintf(buf + n, cap - (size_t) n, "\n");
}

static void fill_attr(uint64_t id, struct fuse_attr *a) {
    struct node *n = &D.nodes[id];
    memset(a, 0, sizeof(*a));
    a->ino = id;
    a->size = n->size;
    if (n->special == 3) {
        char tmp[1024];
        stats_text(tmp, sizeof(tmp));
        a->size = strlen(tmp);
    }
    if (S_ISLNK(n->mode))
        a->size = strlen(n->link);
    a->blocks = (a->size + 511) / 512;
    a->atime = (uint64_t) n->atime.tv_sec;
    a->atimensec = (uint32_t) n->atime.tv_nsec;
    a->mtime = (uint64_t) n->mtime.tv_sec;
    a->mtimensec = (uint32_t) n->mtime.tv_nsec;
    a->ctime = (uint64_t) n->ctime.tv_sec;
    a->ctimensec = (uint32_t) n->ctime.tv_nsec;
    a->mode = n->mode;
    a->nlink = n->nlink;
    a->uid = n->uid;
    a->gid = n->gid;
    a->rdev = n->rdev;
    a->blksize = 4096;
}

static uint64_t attr_timeout(uint64_t id) {
    int sp = D.nodes[id].special;
    return sp == 3 || sp == 4 ? 0 : 1;
}

static void reply_entry(uint64_t unique, uint64_t id, struct fuse_open_out *open) {
    struct fuse_entry_out e = {
        .nodeid = id,
        .generation = D.nodes[id].gen,
        .entry_valid = 1,
        .attr_valid = attr_timeout(id),
    };
    fill_attr(id, &e.attr);
    D.nodes[id].nlookup++;
    D.entry_replies++;
    struct iovec v[2] = {{&e, sizeof(e)}, {open, sizeof(*open)}};
    reply_iov(unique, 0, v, open ? 2 : 1);
}

static void reply_attr(uint64_t unique, uint64_t id) {
    struct fuse_attr_out o = {.attr_valid = attr_timeout(id)};
    fill_attr(id, &o.attr);
    reply(unique, 0, &o, sizeof(o));
}

static void reply_open(uint64_t unique, uint64_t id) {
    struct fuse_open_out o = {.fh = id};
    int sp = D.nodes[id].special;
    if (sp == 1 || sp == 2 || sp == 3)
        o.open_flags = FOPEN_DIRECT_IO;
    D.nodes[id].opens++;
    reply(unique, 0, &o, sizeof(o));
}

static int resize(struct node *n, size_t size) {
    if (size > n->cap) {
        size_t cap = size + (size >> 1) + 4096;
        char *d = realloc(n->data, cap);
        if (d == NULL)
            return -ENOSPC;
        n->data = d;
        n->cap = cap;
    }
    if (size > n->size)
        memset(n->data + n->size, 0, size - n->size);
    n->size = size;
    return 0;
}

static struct attribute *attribute_find(uint64_t id, const char *name) {
    for (int i = 0; i < 64; i++) {
        struct attribute *a = &attributes[i];
        if (a->name != NULL && a->node == id && a->gen == D.nodes[id].gen && strcmp(a->name, name) == 0)
            return a;
    }
    return NULL;
}

// Answers GETXATTR and LISTXATTR: the length alone for size 0.
static void reply_sized(uint64_t unique, uint32_t size, const char *data, size_t len) {
    struct fuse_getxattr_out o = {.size = (uint32_t) len};
    if (size == 0)
        reply(unique, 0, &o, sizeof(o));
    else if (len > size)
        reply(unique, -ERANGE, NULL, 0);
    else
        reply(unique, 0, data, len);
}

static void handle_xattr(uint32_t opcode, uint64_t id, uint64_t u, char *arg) {
    if (!knows_xattrs) {
        reply(u, -ENOSYS, NULL, 0);
        return;
    }
    if (opcode == FUSE_LISTXATTR) {
        static char list[64 * 256];
        size_t len = 0;
        for (int i = 0; i < 64; i++)
            if (attributes[i].name != NULL && attributes[i].node == id && attributes[i].gen == D.nodes[id].gen)
                len += (size_t) sprintf(list + len, "%s", attributes[i].name) + 1;
        reply_sized(u, ((struct fuse_getxattr_in *) arg)->size, list, len);
        return;
    }
    if (opcode == FUSE_SETXATTR) {
        struct fuse_setxattr_in *in = (void *) arg;
        const char *name = arg + FUSE_COMPAT_SETXATTR_IN_SIZE, *value = name + strlen(name) + 1;
        struct attribute *a = attribute_find(id, name);
        int err = a != NULL && (in->flags & XATTR_CREATE) ? -EEXIST : a == NULL && (in->flags & XATTR_REPLACE) ? -ENODATA : 0;
        for (int i = 0; i < 64 && err == 0 && a == NULL; i++)
            if (attributes[i].name == NULL)
                a = &attributes[i];
        if (err == 0 && a == NULL)
            err = -ENOSPC;
        if (err == 0) {
            free(a->name), free(a->value);
            *a = (struct attribute) {strdup(name), id, D.nodes[id].gen, malloc(in->size + 1), in->size};
            memcpy(a->value, value, in->size);
            clock_gettime(CLOCK_REALTIME, &D.nodes[id].ctime);
        }
        reply(u, err, NULL, 0);
        return;
    }
    const char *name = opcode == FUSE_GETXATTR ? arg + sizeof(struct fuse_getxattr_in) : arg;
    struct attribute *a = attribute_find(id, name);
    if (a == NULL) {
        reply(u, -ENODATA, NULL, 0);
    } else if (opcode == FUSE_GETXATTR) {
        reply_sized(u, ((struct fuse_getxattr_in *) arg)->size, a->value, a->size);
    } else {
        free(a->name), free(a->value);
        a->name = NULL;
        reply(u, 0, NULL, 0);
    }
}

static bool interrupted_early(uint64_t unique) {
    for (unsigned i = 0; i < D.nearly; i++)
        if (D.early_intr[i] == unique)
            return true;
    return false;
}

static void handle(char *buf, size_t len) {
    struct fuse_in_header *h = (void *) buf;
    char *arg = buf + sizeof(*h);
    uint64_t id = h->nodeid;
    uint64_t u = h->unique;
    if (len < sizeof(*h) || h->len != len) {
        fprintf(stderr, "fusetest daemon: bad request length\n");
        return;
    }
    pthread_mutex_lock(&D.lock);
    if (h->opcode < 64)
        D.ops[h->opcode]++;
    if (id >= MAX_NODES || (id != 0 && !D.nodes[id].live &&
            h->opcode != FUSE_FORGET && h->opcode != FUSE_INTERRUPT)) {
        reply(u, -ESTALE, NULL, 0);
        goto out;
    }
    struct node *n = &D.nodes[id];
    switch (h->opcode) {
    case FUSE_INIT: {
        struct fuse_init_in *in = (void *) arg;
        D.minor = in->minor;
        struct fuse_init_out o = {
            .major = FUSE_KERNEL_VERSION,
            .minor = FUSE_KERNEL_MINOR_VERSION,
            .max_readahead = in->max_readahead,
            .flags = in->flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_ATOMIC_O_TRUNC | FUSE_MAX_PAGES),
            .max_background = 16,
            .congestion_threshold = 12,
            .max_write = 128 * 1024,
            .time_gran = 1,
            .max_pages = 32,
        };
        reply(u, 0, &o, in->minor < 23 ? FUSE_COMPAT_22_INIT_OUT_SIZE : sizeof(o));
        break;
    }
    case FUSE_DESTROY:
        reply(u, 0, NULL, 0);
        break;
    case FUSE_LOOKUP: {
        D.lookups++;
        struct dent *d = dent_find(id, arg);
        if (d == NULL)
            reply(u, -ENOENT, NULL, 0);
        else
            reply_entry(u, d->child, NULL);
        break;
    }
    case FUSE_FORGET: {
        struct fuse_forget_in *in = (void *) arg;
        D.forgets++;
        D.forgotten += in->nlookup;
        if (id < MAX_NODES && D.nodes[id].live) {
            n->nlookup = in->nlookup > n->nlookup ? 0 : n->nlookup - in->nlookup;
            node_maybe_free(id);
        }
        break;
    }
    case FUSE_BATCH_FORGET: {
        struct fuse_batch_forget_in *in = (void *) arg;
        struct fuse_forget_one *one = (void *) (in + 1);
        D.forgets++;
        for (uint32_t i = 0; i < in->count; i++) {
            uint64_t nid = one[i].nodeid;
            D.forgotten += one[i].nlookup;
            if (nid < MAX_NODES && D.nodes[nid].live) {
                struct node *m = &D.nodes[nid];
                m->nlookup = one[i].nlookup > m->nlookup ? 0 : m->nlookup - one[i].nlookup;
                node_maybe_free(nid);
            }
        }
        break;
    }
    case FUSE_GETATTR:
        reply_attr(u, id);
        break;
    case FUSE_SETATTR: {
        struct fuse_setattr_in *in = (void *) arg;
        if (in->valid & FATTR_MODE)
            n->mode = (n->mode & S_IFMT) | (in->mode & 07777);
        if (in->valid & FATTR_UID)
            n->uid = in->uid;
        if (in->valid & FATTR_GID)
            n->gid = in->gid;
        if (in->valid & FATTR_SIZE) {
            if (!S_ISREG(n->mode)) {
                reply(u, -EINVAL, NULL, 0);
                break;
            }
            int err = resize(n, in->size);
            if (err) {
                reply(u, err, NULL, 0);
                break;
            }
            clock_gettime(CLOCK_REALTIME, &n->mtime);
        }
        if (in->valid & FATTR_ATIME_NOW)
            clock_gettime(CLOCK_REALTIME, &n->atime);
        else if (in->valid & FATTR_ATIME)
            n->atime = (struct timespec) {(time_t) in->atime, in->atimensec};
        if (in->valid & FATTR_MTIME_NOW)
            clock_gettime(CLOCK_REALTIME, &n->mtime);
        else if (in->valid & FATTR_MTIME)
            n->mtime = (struct timespec) {(time_t) in->mtime, in->mtimensec};
        clock_gettime(CLOCK_REALTIME, &n->ctime);
        reply_attr(u, id);
        break;
    }
    case FUSE_READLINK:
        if (!S_ISLNK(n->mode))
            reply(u, -EINVAL, NULL, 0);
        else
            reply(u, 0, n->link, strlen(n->link));
        break;
    case FUSE_SYMLINK: case FUSE_MKNOD: case FUSE_MKDIR: case FUSE_CREATE: {
        const char *name;
        uint32_t mode;
        struct fuse_create_in cin = {0};
        if (h->opcode == FUSE_SYMLINK) {
            name = arg;
            mode = S_IFLNK | 0777;
        } else if (h->opcode == FUSE_MKNOD) {
            struct fuse_mknod_in *in = (void *) arg;
            name = arg + (D.minor < 12 ? FUSE_COMPAT_MKNOD_IN_SIZE : sizeof(*in));
            mode = in->mode;
        } else if (h->opcode == FUSE_MKDIR) {
            struct fuse_mkdir_in *in = (void *) arg;
            name = arg + sizeof(*in);
            mode = S_IFDIR | (in->mode & 07777);
        } else {
            memcpy(&cin, arg, sizeof(cin));
            name = arg + sizeof(cin);
            mode = cin.mode;
        }
        struct dent *d = dent_find(id, name);
        if (d != NULL) {
            if (h->opcode == FUSE_CREATE && !(cin.flags & O_EXCL)) {
                struct fuse_open_out o = {.fh = d->child};
                D.nodes[d->child].opens++;
                reply_entry(u, d->child, &o);
            } else {
                reply(u, -EEXIST, NULL, 0);
            }
            break;
        }
        uint64_t c = node_new(mode);
        if (c == 0) {
            reply(u, -ENOSPC, NULL, 0);
            break;
        }
        D.nodes[c].uid = h->uid;
        D.nodes[c].gid = h->gid;
        if (h->opcode == FUSE_MKNOD)
            D.nodes[c].rdev = ((struct fuse_mknod_in *) arg)->rdev;
        if (h->opcode == FUSE_SYMLINK)
            D.nodes[c].link = strdup(name + strlen(name) + 1);
        if (dent_add(id, name, c) < 0) {
            D.nodes[c].nlink = 0;
            node_maybe_free(c);
            reply(u, -ENOSPC, NULL, 0);
            break;
        }
        if (S_ISDIR(mode))
            n->nlink++;
        clock_gettime(CLOCK_REALTIME, &n->mtime);
        if (h->opcode == FUSE_CREATE) {
            struct fuse_open_out o = {.fh = c};
            D.nodes[c].opens++;
            reply_entry(u, c, &o);
        } else {
            reply_entry(u, c, NULL);
        }
        break;
    }
    case FUSE_LINK: {
        struct fuse_link_in *in = (void *) arg;
        const char *name = arg + sizeof(*in);
        if (in->oldnodeid >= MAX_NODES || !D.nodes[in->oldnodeid].live) {
            reply(u, -ENOENT, NULL, 0);
            break;
        }
        if (S_ISDIR(D.nodes[in->oldnodeid].mode)) {
            reply(u, -EPERM, NULL, 0);
            break;
        }
        if (dent_find(id, name)) {
            reply(u, -EEXIST, NULL, 0);
            break;
        }
        dent_add(id, name, in->oldnodeid);
        D.nodes[in->oldnodeid].nlink++;
        reply_entry(u, in->oldnodeid, NULL);
        break;
    }
    case FUSE_UNLINK: case FUSE_RMDIR: {
        struct dent *d = dent_find(id, arg);
        if (d == NULL) {
            reply(u, -ENOENT, NULL, 0);
            break;
        }
        struct node *c = &D.nodes[d->child];
        bool isdir = S_ISDIR(c->mode);
        if (h->opcode == FUSE_UNLINK && isdir) {
            reply(u, -EISDIR, NULL, 0);
            break;
        }
        if (h->opcode == FUSE_RMDIR && !isdir) {
            reply(u, -ENOTDIR, NULL, 0);
            break;
        }
        if (isdir && !dir_empty(d->child)) {
            reply(u, -ENOTEMPTY, NULL, 0);
            break;
        }
        uint64_t cid = d->child;
        d->used = false;
        c->nlink = isdir ? 0 : c->nlink - 1;
        if (isdir)
            n->nlink--;
        node_maybe_free(cid);
        reply(u, 0, NULL, 0);
        break;
    }
    case FUSE_RENAME: case FUSE_RENAME2: {
        uint64_t newdir;
        uint32_t flags = 0;
        const char *names;
        if (h->opcode == FUSE_RENAME) {
            newdir = ((struct fuse_rename_in *) arg)->newdir;
            names = arg + sizeof(struct fuse_rename_in);
        } else {
            struct fuse_rename2_in *in = (void *) arg;
            newdir = in->newdir;
            flags = in->flags;
            names = arg + sizeof(*in);
        }
        const char *oldname = names, *newname = names + strlen(names) + 1;
        struct dent *s = dent_find(id, oldname);
        if (s == NULL) {
            reply(u, -ENOENT, NULL, 0);
            break;
        }
        struct dent *t = dent_find(newdir, newname);
        if (t == s) {
            reply(u, 0, NULL, 0);
            break;
        }
        if (t != NULL) {
            if (flags & 1) { // RENAME_NOREPLACE
                reply(u, -EEXIST, NULL, 0);
                break;
            }
            struct node *tn = &D.nodes[t->child];
            if (S_ISDIR(tn->mode) && !dir_empty(t->child)) {
                reply(u, -ENOTEMPTY, NULL, 0);
                break;
            }
            uint64_t tid = t->child;
            t->used = false;
            tn->nlink = S_ISDIR(tn->mode) ? 0 : tn->nlink - 1;
            node_maybe_free(tid);
        }
        s->parent = newdir;
        snprintf(s->name, sizeof(s->name), "%s", newname);
        reply(u, 0, NULL, 0);
        break;
    }
    case FUSE_OPEN: {
        struct fuse_open_in *in = (void *) arg;
        if (S_ISDIR(n->mode)) {
            reply(u, -EISDIR, NULL, 0);
            break;
        }
        if ((in->flags & O_TRUNC) && n->special == 0)
            resize(n, 0);
        reply_open(u, id);
        break;
    }
    case FUSE_OPENDIR:
        if (!S_ISDIR(n->mode)) {
            reply(u, -ENOTDIR, NULL, 0);
            break;
        }
        reply_open(u, id);
        break;
    case FUSE_READ: {
        struct fuse_read_in *in = (void *) arg;
        if (n->special == 1) {
            if (interrupted_early(u)) {
                reply(u, -EINTR, NULL, 0);
                break;
            }
            for (int i = 0; i < 64; i++) {
                if (!D.parked[i].used) {
                    D.parked[i] = (struct parked) {true, u, time(NULL) + 10, tfd};
                    break;
                }
            }
            break;
        }
        if (n->special == 2) {
            reply(u, -EIO, NULL, 0);
            break;
        }
        const char *data = n->data;
        size_t size = n->size;
        char tmp[1024];
        if (n->special == 3) {
            stats_text(tmp, sizeof(tmp));
            data = tmp;
            size = strlen(tmp);
        }
        size_t off = in->offset < size ? in->offset : size;
        size_t cnt = size - off < in->size ? size - off : in->size;
        // two pieces to exercise writev on the device
        size_t half = cnt / 2;
        struct iovec v[2] = {{(void *) (data + off), half}, {(void *) (data + off + half), cnt - half}};
        reply_iov(u, 0, v, 2);
        break;
    }
    case FUSE_WRITE: {
        struct fuse_write_in *in = (void *) arg;
        const char *data = arg + (D.minor < 9 ? FUSE_COMPAT_WRITE_IN_SIZE : sizeof(*in));
        if (!S_ISREG(n->mode) || n->special) {
            reply(u, -EACCES, NULL, 0);
            break;
        }
        if (in->offset + in->size > n->size && resize(n, in->offset + in->size) < 0) {
            reply(u, -ENOSPC, NULL, 0);
            break;
        }
        memcpy(n->data + in->offset, data, in->size);
        clock_gettime(CLOCK_REALTIME, &n->mtime);
        struct fuse_write_out o = {.size = in->size};
        reply(u, 0, &o, sizeof(o));
        break;
    }
    case FUSE_STATFS: {
        struct fuse_statfs_out o = {.st = {
            .blocks = 1 << 20, .bfree = 1 << 19, .bavail = 1 << 19,
            .files = MAX_NODES, .ffree = (uint64_t) (MAX_NODES - D.live),
            .bsize = 4096, .namelen = 255, .frsize = 4096,
        }};
        reply(u, 0, &o, D.minor < 4 ? FUSE_COMPAT_STATFS_SIZE : sizeof(o));
        break;
    }
    case FUSE_RELEASE: case FUSE_RELEASEDIR:
        if (n->opens > 0)
            n->opens--;
        node_maybe_free(id);
        reply(u, 0, NULL, 0);
        break;
    case FUSE_FLUSH: case FUSE_FSYNC: case FUSE_FSYNCDIR: case FUSE_ACCESS:
        reply(u, 0, NULL, 0);
        break;
    case FUSE_READDIR: {
        struct fuse_read_in *in = (void *) arg;
        char *out = calloc(1, in->size);
        size_t pos = 0;
        uint64_t idx = 0;
        // cookie k means "start after the k-th entry": ".", "..", then dents
        for (int i = -2; i < MAX_DENTS; i++) {
            const char *name;
            uint64_t ino;
            uint32_t type;
            if (i == -2) { name = "."; ino = id; type = DT_DIR; }
            else if (i == -1) { name = ".."; ino = id; type = DT_DIR; }
            else {
                if (!D.dents[i].used || D.dents[i].parent != id)
                    continue;
                name = D.dents[i].name;
                ino = D.dents[i].child;
                type = (D.nodes[ino].mode & S_IFMT) >> 12;
            }
            idx++;
            if (idx <= in->offset)
                continue;
            size_t nl = strlen(name);
            size_t rec = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + nl);
            if (pos + rec > in->size)
                break;
            struct fuse_dirent *de = (void *) (out + pos);
            de->ino = ino;
            de->off = idx;
            de->namelen = (uint32_t) nl;
            de->type = type;
            memcpy(de->name, name, nl);
            pos += rec;
        }
        reply(u, 0, out, pos);
        free(out);
        break;
    }
    case FUSE_INTERRUPT: {
        struct fuse_interrupt_in *in = (void *) arg;
        D.interrupts++;
        bool found = false;
        for (int i = 0; i < 64; i++) {
            if (D.parked[i].used && D.parked[i].unique == in->unique) {
                D.parked[i].used = false;
                int saved = tfd;
                tfd = D.parked[i].fd;
                reply(in->unique, -EINTR, NULL, 0);
                tfd = saved;
                found = true;
            }
        }
        if (!found && D.nearly < 64)
            D.early_intr[D.nearly++] = in->unique;
        break; // no reply to INTERRUPT itself
    }
    case FUSE_SETXATTR: case FUSE_GETXATTR: case FUSE_LISTXATTR: case FUSE_REMOVEXATTR:
        handle_xattr(h->opcode, id, u, arg);
        break;
    default:
        reply(u, -ENOSYS, NULL, 0);
        break;
    }
out:
    pthread_mutex_unlock(&D.lock);
}

static bool use_poll;

static void *worker(void *arg) {
    bool poller = arg == (void *) 1 && use_poll;
    tfd = D.fd;
    if (arg == (void *) 2) {
        // FUSE_DEV_IOC_CLONE: a second descriptor on the same connection
        int c = open("/dev/fuse", O_RDWR | O_CLOEXEC);
        uint32_t src = (uint32_t) D.fd;
        if (c >= 0 && ioctl(c, FUSE_DEV_IOC_CLONE, &src) == 0)
            tfd = c;
        else
            fprintf(stderr, "fusetest daemon: clone failed: %s\n", strerror(errno));
    }
    char *buf = malloc(BUFSZ);
    for (;;) {
        if (poller) {
            struct pollfd p = {.fd = tfd, .events = POLLIN};
            int r = poll(&p, 1, -1);
            if (r < 0 && errno == EINTR)
                continue;
            if (p.revents & (POLLERR | POLLHUP))
                break;
        }
        ssize_t n = read(tfd, buf, BUFSZ);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ENOENT)
                continue;
            if (errno != ENODEV)
                fprintf(stderr, "fusetest daemon: read: %s\n", strerror(errno));
            break;
        }
        if (tfd != D.fd)
            __atomic_fetch_add(&clone_reads, 1, __ATOMIC_RELAXED);
        handle(buf, (size_t) n);
    }
    free(buf);
    return NULL;
}

static void *watchdog(void *arg) {
    (void) arg;
    for (;;) {
        usleep(200000);
        pthread_mutex_lock(&D.lock);
        time_t now = time(NULL);
        for (int i = 0; i < 64; i++) {
            if (D.parked[i].used && now >= D.parked[i].deadline) {
                D.parked[i].used = false;
                tfd = D.parked[i].fd;
                reply(D.parked[i].unique, 0, "late\n", 5);
            }
        }
        pthread_mutex_unlock(&D.lock);
    }
    return NULL;
}

static uint64_t add_file(uint64_t parent, const char *name, uint32_t mode, const char *data, size_t len) {
    uint64_t c = node_new(mode);
    if (data != NULL) {
        resize(&D.nodes[c], len);
        memcpy(D.nodes[c].data, data, len);
    }
    dent_add(parent, name, c);
    if (S_ISDIR(mode))
        D.nodes[parent].nlink++;
    return c;
}

static unsigned char big_byte(size_t i) {
    return (unsigned char) ((i * 7 + i / 4096) & 0xff);
}

static void daemon_setup(void) {
    struct node *root = &D.nodes[FUSE_ROOT_ID];
    root->live = true;
    root->mode = S_IFDIR | 0755;
    root->nlink = 2;
    clock_gettime(CLOCK_REALTIME, &root->mtime);
    root->atime = root->ctime = root->mtime;
    D.live = 1;
    add_file(1, "hello", S_IFREG | 0644, "hello world\n", 12);
    char *big = malloc(BIG_SIZE);
    for (size_t i = 0; i < BIG_SIZE; i++)
        big[i] = (char) big_byte(i);
    add_file(1, "big", S_IFREG | 0644, big, BIG_SIZE);
    free(big);
    uint64_t dir = add_file(1, "dir", S_IFDIR | 0755, NULL, 0);
    add_file(dir, "sub", S_IFREG | 0644, "sub\n", 4);
    uint64_t l = add_file(1, "link", S_IFLNK | 0777, NULL, 0);
    D.nodes[l].link = strdup("hello");
    D.nodes[add_file(1, "slow", S_IFREG | 0644, NULL, 0)].special = 1;
    D.nodes[add_file(1, "eio", S_IFREG | 0644, NULL, 0)].special = 2;
    D.nodes[add_file(1, ".stats", S_IFREG | 0444, NULL, 0)].special = 3;
    D.nodes[add_file(1, "nocache", S_IFREG | 0644, "x", 1)].special = 4;
}

// Opens the device and mounts it; returns the device fd.
static int do_mount(const char *mnt) {
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open /dev/fuse: %s\n", strerror(errno));
        return -1;
    }
    char opts[128];
    snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=%u,group_id=%u,default_permissions",
            fd, getuid(), getgid());
    if (mount("fusetest", mnt, "fuse.fusetest", MS_NOSUID | MS_NODEV, opts) < 0) {
        fprintf(stderr, "mount %s: %s\n", mnt, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

// Forks a daemon serving fd; returns its pid.
static pid_t start_daemon(int fd, int threads, bool poll_mode) {
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    D.fd = fd;
    use_clone = knows_xattrs = threads > 1;
    use_poll = poll_mode;
    daemon_setup();
    pthread_t t;
    pthread_create(&t, NULL, watchdog, NULL);
    pthread_t workers[8];
    for (int i = 1; i < threads; i++)
        if (pthread_create(&workers[i], NULL, worker, i == 1 && use_clone ? (void *) 2 : NULL) != 0)
            fprintf(stderr, "fusetest daemon: pthread_create failed\n");
    worker((void *) 1);
    _exit(0);
}

// ===================== client =====================

static int passed, failed;
static const char *A, *B;

static void ok(const char *name) {
    printf("ok %s\n", name);
    fflush(stdout);
    passed++;
}

static void fail(const char *name, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("FAIL %s: ", name);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
    failed++;
}

static void info(const char *name, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("info %s: ", name);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static char *pth(const char *base, const char *rel) {
    static char bufs[8][4096];
    static int k;
    char *b = bufs[k++ & 7];
    snprintf(b, 4096, "%s/%s", base, rel);
    return b;
}

static ssize_t read_file(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf + total, cap - total);
        if (n < 0) {
            int e = errno;
            close(fd);
            return -e;
        }
        if (n == 0)
            break;
        total += (size_t) n;
        if (total == cap)
            break;
    }
    close(fd);
    return (ssize_t) total;
}

static int stat_value(const char *key, unsigned long long *out) {
    char buf[1024];
    ssize_t n = read_file(pth(A, ".stats"), buf, sizeof(buf) - 1);
    if (n < 0)
        return (int) n;
    buf[n] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "%s=", key);
    char *p = strstr(buf, pat);
    if (p == NULL)
        return -EINVAL;
    *out = strtoull(p + strlen(pat), NULL, 10);
    return 0;
}

#define CHECK(name, cond, ...) do { if (cond) ok(name); else fail(name, __VA_ARGS__); } while (0)

static void t_basic(void) {
    struct stat st;
    CHECK("stat-root", stat(A, &st) == 0 && S_ISDIR(st.st_mode), "errno %d mode %o", errno, st.st_mode);
    char buf[64];
    ssize_t n = read_file(pth(A, "hello"), buf, sizeof(buf));
    CHECK("read-hello", n == 12 && memcmp(buf, "hello world\n", 12) == 0, "n=%zd", n);
    int fd = open(pth(A, "hello"), O_RDONLY);
    n = pread(fd, buf, 6, 6);
    CHECK("pread", n == 6 && memcmp(buf, "world\n", 6) == 0, "n=%zd", n);
    off_t end = lseek(fd, 0, SEEK_END);
    CHECK("lseek-end", end == 12, "end=%lld", (long long) end);
    CHECK("fstat", fstat(fd, &st) == 0 && st.st_size == 12 && S_ISREG(st.st_mode), "size %lld", (long long) st.st_size);
    close(fd);
    n = read_file(pth(A, "dir/sub"), buf, sizeof(buf));
    CHECK("read-subdir", n == 4 && memcmp(buf, "sub\n", 4) == 0, "n=%zd", n);
    n = readlink(pth(A, "link"), buf, sizeof(buf));
    CHECK("readlink", n == 5 && memcmp(buf, "hello", 5) == 0, "n=%zd errno %d", n, errno);
    CHECK("stat-through-symlink", stat(pth(A, "link"), &st) == 0 && st.st_size == 12, "errno %d", errno);
    CHECK("lstat-symlink", lstat(pth(A, "link"), &st) == 0 && S_ISLNK(st.st_mode), "errno %d", errno);
    // libfuse's passthrough_ll reads attributes from an O_PATH descriptor
    // of a symbolic link with fstatat and an empty path
    int pfd = open(pth(A, "link"), O_PATH | O_NOFOLLOW);
    errno = 0;
    CHECK("fstatat-empty-path", pfd >= 0 && fstatat(pfd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(st.st_mode), "fd %d errno %d", pfd, errno);
    if (pfd >= 0)
        close(pfd);
    errno = 0;
    CHECK("enoent", stat(pth(A, "missing"), &st) < 0 && errno == ENOENT, "errno %d", errno);
    n = read_file(pth(A, "eio"), buf, sizeof(buf));
    CHECK("read-eio", n == -EIO, "n=%zd", n);
    errno = 0;
    CHECK("readlink-einval", readlink(pth(A, "hello"), buf, sizeof(buf)) < 0 && errno == EINVAL, "errno %d", errno);
    struct statfs sf;
    CHECK("statfs", statfs(A, &sf) == 0 && sf.f_type == 0x65735546 && sf.f_bsize == 4096 && sf.f_namelen == 255,
            "type %lx bsize %ld", (long) sf.f_type, (long) sf.f_bsize);
    CHECK("access", access(pth(A, "hello"), R_OK) == 0, "errno %d", errno);
}

static void t_readdir_root(void) {
    DIR *d = opendir(A);
    if (d == NULL) {
        fail("readdir-root", "opendir errno %d", errno);
        return;
    }
    int seen = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, "hello") && e->d_type == DT_REG) seen |= 1;
        if (!strcmp(e->d_name, "big")) seen |= 2;
        if (!strcmp(e->d_name, "dir") && e->d_type == DT_DIR) seen |= 4;
        if (!strcmp(e->d_name, "link") && e->d_type == DT_LNK) seen |= 8;
        if (!strcmp(e->d_name, ".")) seen |= 16;
    }
    closedir(d);
    CHECK("readdir-root", seen == 31, "seen mask %d", seen);
}

static bool check_big(const char *buf, size_t off, size_t len) {
    for (size_t i = 0; i < len; i++)
        if ((unsigned char) buf[i] != big_byte(off + i))
            return false;
    return true;
}

static void t_big(void) {
    char *buf = malloc(BIG_SIZE + 1);
    int fd = open(pth(A, "big"), O_RDONLY);
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf + total, 12345);
        if (n <= 0)
            break;
        total += (size_t) n;
    }
    close(fd);
    CHECK("read-big-odd-chunks", total == BIG_SIZE && check_big(buf, 0, BIG_SIZE), "total %zu", total);
    ssize_t n = read_file(pth(A, "big"), buf, BIG_SIZE + 1);
    CHECK("read-big-one-call", n == BIG_SIZE && check_big(buf, 0, BIG_SIZE), "n=%zd", n);
    free(buf);
}

struct conc_arg { int seed; int bad; };

static void *conc_reader(void *p) {
    struct conc_arg *a = p;
    int fd = open(pth(A, "big"), O_RDONLY);
    unsigned s = (unsigned) a->seed;
    char buf[8192];
    for (int i = 0; i < 60; i++) {
        s = s * 1103515245u + 12345u;
        size_t off = s % (BIG_SIZE - sizeof(buf));
        ssize_t n = pread(fd, buf, sizeof(buf), (off_t) off);
        if (n != (ssize_t) sizeof(buf) || !check_big(buf, off, sizeof(buf)))
            a->bad++;
    }
    close(fd);
    return NULL;
}

// Processes rather than threads: see "fusetest threads" for the thread variant.
static void t_concurrent(void) {
    pid_t kids[6];
    for (int i = 0; i < 6; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            struct conc_arg a = {i + 1, 0};
            conc_reader(&a);
            _exit(a.bad ? 1 : 0);
        }
    }
    int bad = 0;
    for (int i = 0; i < 6; i++) {
        int st = 0;
        waitpid(kids[i], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            bad++;
    }
    CHECK("concurrent-preads", bad == 0, "%d readers failed", bad);
}

// Six threads of one process reading `path` (default: the FUSE file "big").
static int run_threads(const char *mnt) {
    A = mnt;
    pthread_t t[6];
    struct conc_arg a[6];
    bool ok_t[6];
    for (int i = 0; i < 6; i++) {
        a[i] = (struct conc_arg) {i + 1, 0};
        ok_t[i] = pthread_create(&t[i], NULL, conc_reader, &a[i]) == 0;
    }
    int bad = 0, created = 0;
    for (int i = 0; i < 6; i++) {
        if (!ok_t[i])
            continue;
        created++;
        pthread_join(t[i], NULL);
        bad += a[i].bad;
    }
    printf("threads-done created=%d bad=%d\n", created, bad);
    bad += 6 - created;
    return bad != 0;
}

static int run_threads_plain(const char *dir) {
    mkdir(dir, 0755);
    int fd = open(pth(dir, "big"), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    char *big = malloc(BIG_SIZE);
    for (size_t i = 0; i < BIG_SIZE; i++)
        big[i] = (char) big_byte(i);
    write(fd, big, BIG_SIZE);
    close(fd);
    free(big);
    return run_threads(dir);
}

static int run_threads_mounted(const char *mnt) {
    mkdir(mnt, 0755);
    int fd = do_mount(mnt);
    if (fd < 0)
        return 2;
    pid_t d = start_daemon(fd, 4, true);
    close(fd);
    int r = run_threads(mnt);
    umount(mnt);
    waitpid(d, NULL, 0);
    return r;
}

static void t_write(void) {
    const char *f = pth(A, "w1");
    int fd = open(f, O_CREAT | O_RDWR | O_EXCL, 0640);
    CHECK("create", fd >= 0, "errno %d", errno);
    if (fd < 0)
        return;
    CHECK("write", write(fd, "abcdef", 6) == 6, "errno %d", errno);
    char buf[64];
    CHECK("pread-after-write", pread(fd, buf, 6, 0) == 6 && !memcmp(buf, "abcdef", 6), "mismatch");
    struct stat st;
    CHECK("fstat-size", fstat(fd, &st) == 0 && st.st_size == 6 && (st.st_mode & 0777) == (0640 & ~0022 & 0777),
            "size %lld mode %o", (long long) st.st_size, st.st_mode);
    CHECK("ftruncate-grow", ftruncate(fd, 100) == 0 && fstat(fd, &st) == 0 && st.st_size == 100, "size %lld", (long long) st.st_size);
    CHECK("ftruncate-shrink", ftruncate(fd, 3) == 0 && fstat(fd, &st) == 0 && st.st_size == 3, "size %lld", (long long) st.st_size);
    CHECK("fsync", fsync(fd) == 0, "errno %d", errno);
    int dfd = open(A, O_RDONLY | O_DIRECTORY);
    CHECK("fsyncdir", dfd >= 0 && fsync(dfd) == 0, "errno %d", errno);
    close(dfd);
    CHECK("fdatasync", fdatasync(fd) == 0, "errno %d", errno);
    CHECK("close-after-write", close(fd) == 0, "errno %d", errno);
    fd = open(f, O_WRONLY | O_APPEND);
    CHECK("append", fd >= 0 && write(fd, "XYZ", 3) == 3, "errno %d", errno);
    close(fd);
    ssize_t n = read_file(f, buf, sizeof(buf));
    CHECK("append-content", n == 6 && !memcmp(buf, "abcXYZ", 6), "n=%zd", n);
    errno = 0;
    CHECK("create-excl-exists", open(f, O_CREAT | O_EXCL | O_RDWR, 0644) < 0 && errno == EEXIST, "errno %d", errno);
    fd = open(f, O_RDWR | O_TRUNC);
    CHECK("open-trunc", fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 0, "size %lld", (long long) st.st_size);
    close(fd);
    CHECK("chmod", chmod(f, 0600) == 0 && stat(f, &st) == 0 && (st.st_mode & 07777) == 0600, "mode %o", st.st_mode);
    CHECK("chown", chown(f, 1234, 5678) == 0 && stat(f, &st) == 0 && st.st_uid == 1234 && st.st_gid == 5678,
            "uid %u gid %u", st.st_uid, st.st_gid);
    struct timespec ts[2] = {{1000000000, 5}, {1200000000, 7}};
    CHECK("utimensat", utimensat(AT_FDCWD, f, ts, 0) == 0 && stat(f, &st) == 0 && st.st_mtime == 1200000000 &&
            st.st_atime == 1000000000, "mtime %lld", (long long) st.st_mtime);
    struct timespec omit[2] = {{0, UTIME_OMIT}, {0, UTIME_NOW}};
    CHECK("utimensat-now-omit", utimensat(AT_FDCWD, f, omit, 0) == 0 && stat(f, &st) == 0 &&
            st.st_atime == 1000000000 && st.st_mtime > 1200000000, "atime %lld", (long long) st.st_atime);
    CHECK("truncate-path", truncate(f, 10) == 0 && stat(f, &st) == 0 && st.st_size == 10, "size %lld", (long long) st.st_size);

    // a write larger than max_write
    size_t big = 3 << 20;
    char *data = malloc(big), *back = malloc(big);
    for (size_t i = 0; i < big; i++)
        data[i] = (char) (i * 13 + 1);
    fd = open(pth(A, "w2"), O_CREAT | O_RDWR | O_TRUNC, 0644);
    ssize_t w = write(fd, data, big);
    close(fd);
    n = read_file(pth(A, "w2"), back, big);
    CHECK("large-write", w == (ssize_t) big && n == (ssize_t) big && !memcmp(data, back, big), "w=%zd n=%zd", w, n);
    free(data);
    free(back);
    unlink(pth(A, "w2"));
}

static void t_namespace(void) {
    struct stat st;
    CHECK("mkdir", mkdir(pth(A, "d1"), 0755) == 0 && stat(pth(A, "d1"), &st) == 0 && S_ISDIR(st.st_mode), "errno %d", errno);
    errno = 0;
    CHECK("mkdir-exists", mkdir(pth(A, "d1"), 0755) < 0 && errno == EEXIST, "errno %d", errno);
    int fd = open(pth(A, "d1/f"), O_CREAT | O_WRONLY, 0644);
    close(fd);
    errno = 0;
    CHECK("rmdir-notempty", rmdir(pth(A, "d1")) < 0 && errno == ENOTEMPTY, "errno %d", errno);
    errno = 0;
    CHECK("unlink-dir", unlink(pth(A, "d1")) < 0 && errno == EISDIR, "errno %d", errno);
    CHECK("rename-file", rename(pth(A, "d1/f"), pth(A, "d1/g")) == 0 && stat(pth(A, "d1/g"), &st) == 0 &&
            stat(pth(A, "d1/f"), &st) < 0 && errno == ENOENT, "errno %d", errno);
    fd = open(pth(A, "d1/h"), O_CREAT | O_WRONLY, 0644);
    write(fd, "h", 1);
    close(fd);
    CHECK("rename-replace", rename(pth(A, "d1/h"), pth(A, "d1/g")) == 0 && stat(pth(A, "d1/g"), &st) == 0 &&
            st.st_size == 1, "errno %d", errno);
    CHECK("mkdir-2", mkdir(pth(A, "d2"), 0700) == 0, "errno %d", errno);
    CHECK("rename-across-dirs", rename(pth(A, "d1/g"), pth(A, "d2/g")) == 0 && stat(pth(A, "d2/g"), &st) == 0, "errno %d", errno);
    CHECK("rename-dir", rename(pth(A, "d2"), pth(A, "d3")) == 0 && stat(pth(A, "d3/g"), &st) == 0, "errno %d", errno);
    CHECK("symlink", symlink("d3/g", pth(A, "sl")) == 0 && stat(pth(A, "sl"), &st) == 0 && st.st_size == 1, "errno %d", errno);
    char buf[64];
    ssize_t n = readlink(pth(A, "sl"), buf, sizeof(buf));
    CHECK("symlink-readlink", n == 4 && !memcmp(buf, "d3/g", 4), "n=%zd", n);
    CHECK("link", link(pth(A, "d3/g"), pth(A, "hl")) == 0 && stat(pth(A, "hl"), &st) == 0 && st.st_nlink == 2, "nlink %lu errno %d",
            (unsigned long) st.st_nlink, errno);
    fd = open(pth(A, "hl"), O_WRONLY | O_APPEND);
    write(fd, "!", 1);
    close(fd);
    n = read_file(pth(A, "d3/g"), buf, sizeof(buf));
    CHECK("link-shared-content", n == 2 && !memcmp(buf, "h!", 2), "n=%zd", n);
    CHECK("mkfifo", mkfifo(pth(A, "fifo"), 0644) == 0 && stat(pth(A, "fifo"), &st) == 0 && S_ISFIFO(st.st_mode), "errno %d", errno);
    CHECK("unlink", unlink(pth(A, "hl")) == 0 && unlink(pth(A, "sl")) == 0 && unlink(pth(A, "fifo")) == 0 &&
            unlink(pth(A, "d3/g")) == 0, "errno %d", errno);
    CHECK("rmdir", rmdir(pth(A, "d3")) == 0 && rmdir(pth(A, "d1")) == 0, "errno %d", errno);
    char cwd[4096];
    char want[4096];
    snprintf(want, sizeof(want), "%s/dir", A);
    CHECK("chdir-getcwd", chdir(want) == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, want), "cwd %s", cwd);
    int r = open("sub", O_RDONLY);
    CHECK("relative-open", r >= 0, "errno %d", errno);
    close(r);
    chdir("/");
}

static void t_bigdir(void) {
    const char *d = pth(A, "many");
    mkdir(d, 0755);
    char name[4096];
    int made = 0;
    for (int i = 0; i < 600; i++) {
        snprintf(name, sizeof(name), "%s/entry-with-a-fairly-long-name-to-fill-readdir-buffers-%04d", d, i);
        if (mknod(name, S_IFREG | 0644, 0) == 0)
            made++;
    }
    // small getdents buffers force the cookie step-back path
    int fd = open(d, O_RDONLY | O_DIRECTORY);
    char buf[700];
    static unsigned char seen[600];
    memset(seen, 0, sizeof(seen));
    int count = 0, dup = 0;
    for (;;) {
        long n = syscall(SYS_getdents64, fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        for (long off = 0; off < n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *e = (void *) (buf + off);
            const char *p = strrchr(e->name, '-');
            if (strncmp(e->name, "entry-", 6) == 0 && p) {
                int k = atoi(p + 1);
                if (k >= 0 && k < 600) {
                    if (seen[k]) dup++;
                    seen[k] = 1;
                    count++;
                }
            }
            off += e->reclen;
        }
    }
    close(fd);
    CHECK("readdir-600", made == 600 && count == 600 && dup == 0, "made %d count %d dup %d", made, count, dup);
    int gone = 0;
    for (int i = 0; i < 600; i++) {
        snprintf(name, sizeof(name), "%s/entry-with-a-fairly-long-name-to-fill-readdir-buffers-%04d", d, i);
        if (unlink(name) == 0)
            gone++;
    }
    CHECK("unlink-600", gone == 600 && rmdir(d) == 0, "gone %d errno %d", gone, errno);
}

static void t_cache(void) {
    unsigned long long a, b, c;
    struct stat st;
    stat(pth(A, "dir/sub"), &st);
    if (stat_value("lookups", &a) < 0) {
        fail("entry-cache", "no stats");
        return;
    }
    stat(pth(A, "dir/sub"), &st);
    stat(pth(A, "dir/sub"), &st);
    stat_value("lookups", &b);
    sleep(2);
    stat(pth(A, "dir/sub"), &st);
    stat_value("lookups", &c);
    // .stats has a zero entry timeout and is looked up by each stat_value
    unsigned long long hits = b - a, after = c - b;
    CHECK("entry-cache-hit", hits <= 1, "%llu lookups within the timeout", hits);
    CHECK("entry-cache-expiry", after >= 2, "%llu lookups after the timeout", after);
}

static volatile sig_atomic_t got_usr1;
static void on_usr1(int sig) { (void) sig; got_usr1 = 1; }

static void t_interrupt(void) {
    struct sigaction sa = {0};
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL); // no SA_RESTART
    unsigned long long before = 0, after = 0;
    stat_value("interrupts", &before);
    pid_t parent = getpid();
    pid_t k = fork();
    if (k == 0) {
        usleep(500000);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    int fd = open(pth(A, "slow"), O_RDONLY);
    char buf[16];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    errno = 0;
    ssize_t n = read(fd, buf, sizeof(buf));
    int e = errno;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    close(fd);
    waitpid(k, NULL, 0);
    double secs = (double) (t1.tv_sec - t0.tv_sec) + (double) (t1.tv_nsec - t0.tv_nsec) / 1e9;
    stat_value("interrupts", &after);
    CHECK("interrupt-eintr", n < 0 && e == EINTR && got_usr1 && secs < 5, "n=%zd errno %d after %.2fs", n, e, secs);
    CHECK("interrupt-sent", after > before, "daemon saw %llu interrupts", after - before);
    signal(SIGUSR1, SIG_DFL);

    // SIGKILL while blocked in the daemon
    pid_t c = fork();
    if (c == 0) {
        int f = open(pth(A, "slow"), O_RDONLY);
        read(f, buf, sizeof(buf));
        _exit(3);
    }
    usleep(500000);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    kill(c, SIGKILL);
    int status = 0;
    waitpid(c, &status, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    secs = (double) (t1.tv_sec - t0.tv_sec) + (double) (t1.tv_nsec - t0.tv_nsec) / 1e9;
    CHECK("sigkill-blocked-reader", WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && secs < 5,
            "status %#x after %.2fs", status, secs);
}

static void t_mmap(void) {
    int fd = open(pth(A, "big"), O_RDONLY);
    char *m = mmap(NULL, BIG_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK("mmap-private-read", m != MAP_FAILED && check_big(m, 0, BIG_SIZE), "errno %d", errno);
    if (m != MAP_FAILED)
        munmap(m, BIG_SIZE);
    m = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 4096);
    CHECK("mmap-shared-readonly", m != MAP_FAILED && check_big(m, 4096, 8192), "errno %d", errno);
    if (m != MAP_FAILED)
        munmap(m, 8192);
    close(fd);
    fd = open(pth(A, "mm"), O_CREAT | O_RDWR, 0644);
    ftruncate(fd, 4096);
    m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        info("mmap-shared-write", "refused with errno %d (%s)", errno, strerror(errno));
    } else {
        memcpy(m, "shared", 6);
        msync(m, 4096, MS_SYNC);
        munmap(m, 4096);
        char buf[8] = {0};
        pread(fd, buf, 6, 0);
        info("mmap-shared-write", "mapped; read back \"%.6s\"", buf);
    }
    close(fd);
    unlink(pth(A, "mm"));
}

static void t_exec(void) {
    char self[4096];
    ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (len < 0) {
        fail("exec-from-mount", "readlink /proc/self/exe errno %d", errno);
        return;
    }
    self[len] = '\0';
    int in = open(self, O_RDONLY);
    int out = open(pth(A, "exe"), O_CREAT | O_WRONLY | O_TRUNC, 0755);
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        write(out, buf, (size_t) n);
    close(in);
    close(out);
    int p[2];
    pipe(p);
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        execl(pth(A, "exe"), "exe", "hello", (char *) NULL);
        _exit(127);
    }
    close(p[1]);
    char outbuf[64] = {0};
    n = read(p[0], outbuf, sizeof(outbuf) - 1);
    close(p[0]);
    int status;
    waitpid(c, &status, 0);
    CHECK("exec-from-mount", n > 0 && strstr(outbuf, "exec-ok") && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "status %#x output %s", status, outbuf);
    unlink(pth(A, "exe"));
}

static void t_flock(void) {
    int a = open(pth(A, "hello"), O_RDONLY), b = open(pth(A, "hello"), O_RDONLY);
    CHECK("flock-ex", flock(a, LOCK_EX) == 0, "errno %d", errno);
    errno = 0;
    CHECK("flock-conflict", flock(b, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK, "errno %d", errno);
    CHECK("flock-release", flock(a, LOCK_UN) == 0 && flock(b, LOCK_SH | LOCK_NB) == 0, "errno %d", errno);
    close(a);
    close(b);
}

static void t_forget(void) {
    unsigned long long base, now, forgotten0, forgotten1;
    struct stat st;
    stat_value("live", &base);
    stat_value("forgotten", &forgotten0);
    for (int i = 0; i < 20; i++) {
        char *f = pth(A, "tmpnode");
        int fd = open(f, O_CREAT | O_RDWR, 0644);
        write(fd, "x", 1);
        close(fd);
        stat(f, &st);
        unlink(f);
    }
    bool back = false;
    for (int i = 0; i < 30 && !back; i++) {
        stat_value("live", &now);
        back = now == base;
        if (!back)
            usleep(100000);
    }
    stat_value("forgotten", &forgotten1);
    CHECK("forget-after-unlink", back, "live %llu, baseline %llu", now, base);
    CHECK("forget-counts", forgotten1 - forgotten0 >= 20, "forgot %llu lookups", forgotten1 - forgotten0);
}

// The daemon decides about extended attributes, and one that does not know
// the requests is a file system without any.
static void t_xattr(void) {
    char buf[70000], big[20000];
    const char *file = pth(A, "dir/sub");
    struct stat before, after;
    stat(file, &before);
    usleep(20000);
    errno = 0;
    CHECK("xattr-absent", getxattr(file, "user.a", buf, 10) == -1 && errno == ENODATA, "errno %d", errno);
    CHECK("xattr-set", setxattr(file, "user.a", "value", 5, XATTR_CREATE) == 0, "errno %d", errno);
    CHECK("xattr-ctime", stat(file, &after) == 0 && (after.st_ctim.tv_sec != before.st_ctim.tv_sec ||
            after.st_ctim.tv_nsec != before.st_ctim.tv_nsec), "unchanged");
    errno = 0;
    CHECK("xattr-create", setxattr(file, "user.a", "v", 1, XATTR_CREATE) == -1 && errno == EEXIST, "errno %d", errno);
    CHECK("xattr-get", getxattr(file, "user.a", NULL, 0) == 5 && getxattr(file, "user.a", buf, sizeof(buf)) == 5 &&
            memcmp(buf, "value", 5) == 0, "errno %d", errno);
    errno = 0;
    CHECK("xattr-erange", getxattr(file, "user.a", buf, 4) == -1 && errno == ERANGE, "errno %d", errno);
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char) big_byte(i);
    int fd = open(file, O_RDONLY);
    CHECK("xattr-fd", fsetxattr(fd, "trusted.big", big, sizeof(big), 0) == 0 &&
            fgetxattr(fd, "trusted.big", buf, sizeof(buf)) == sizeof(big) && memcmp(buf, big, sizeof(big)) == 0,
            "errno %d", errno);
    close(fd);
    CHECK("xattr-list", listxattr(file, NULL, 0) == 19 && listxattr(file, buf, sizeof(buf)) == 19 &&
            memcmp(buf, "user.a\0trusted.big", 19) == 0, "errno %d", errno);
    CHECK("xattr-remove", removexattr(file, "trusted.big") == 0 && removexattr(file, "user.a") == 0 &&
            listxattr(file, buf, sizeof(buf)) == 0, "errno %d", errno);
    const char *other = pth(B, "hello");
    int fine = 1;
    for (int i = 0; i < 2; i++) {
        fine &= getxattr(other, "user.a", buf, 9) == -1 && errno == EOPNOTSUPP;
        fine &= setxattr(other, "user.a", "", 0, 0) == -1 && errno == EOPNOTSUPP;
        fine &= listxattr(other, buf, 9) == -1 && errno == EOPNOTSUPP;
        fine &= removexattr(other, "user.a") == -1 && errno == EOPNOTSUPP;
    }
    CHECK("xattr-enosys", fine, "errno %d", errno);
}

static void t_two_mounts(void) {
    char buf[64];
    ssize_t n = read_file(pth(A, "hello"), buf, sizeof(buf));
    int fd = open(pth(B, "copy"), O_CREAT | O_WRONLY, 0644);
    write(fd, buf, (size_t) n);
    close(fd);
    char back[64];
    ssize_t m = read_file(pth(B, "copy"), back, sizeof(back));
    CHECK("two-mounts-copy", n == 12 && m == 12 && !memcmp(buf, back, 12), "n=%zd m=%zd", n, m);
    struct stat sa, sb;
    stat(A, &sa);
    stat(B, &sb);
    CHECK("two-mounts-distinct-dev", sa.st_dev != sb.st_dev, "same st_dev");
}

// A daemon that stops answering holds up only callers on its own mount:
// /proc/self/mountinfo lists the mount without asking it.
static void t_mountinfo_stopped_daemon(pid_t daemon_b) {
    kill(daemon_b, SIGSTOP);
    usleep(1300000); // past the root's attribute timeout
    pid_t c = fork();
    if (c == 0) {
        int f = open("/proc/self/mountinfo", O_RDONLY);
        char buf[4096];
        ssize_t n, total = 0;
        while (f >= 0 && (n = read(f, buf, sizeof(buf))) > 0)
            total += n;
        _exit(f >= 0 && total > 0 ? 0 : 1);
    }
    int status = -1;
    for (int i = 0; i < 100; i++) {
        if (waitpid(c, &status, WNOHANG) == c)
            break;
        usleep(50000);
    }
    bool done = status != -1;
    if (!done) {
        kill(c, SIGKILL);
        waitpid(c, &status, 0);
    }
    kill(daemon_b, SIGCONT);
    CHECK("mountinfo-stopped-daemon", done && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "%s, status %#x", done ? "finished" : "still reading after 5 s", status);
}

static void t_daemon_death(pid_t daemon_b) {
    int fd = open(pth(B, "copy"), O_RDONLY);
    kill(daemon_b, SIGKILL);
    waitpid(daemon_b, NULL, 0);
    struct stat st;
    errno = 0;
    int r = stat(pth(B, "hello"), &st);
    CHECK("dead-daemon-enotconn", r < 0 && errno == ENOTCONN, "r=%d errno %d", r, errno);
    char buf[4];
    errno = 0;
    ssize_t n = read(fd, buf, sizeof(buf));
    // Linux reports EIO when the read goes through its page cache
    CHECK("dead-daemon-open-file", n < 0 && (errno == ENOTCONN || errno == ECONNABORTED || errno == EIO), "n=%zd errno %d", n, errno);
    close(fd);
    CHECK("dead-daemon-umount", umount(B) == 0, "errno %d", errno);
}

static void t_allow_other(void) {
    // mounted by root without allow_other: another user is refused
    pid_t c = fork();
    if (c == 0) {
        if (setgid(1000) || setuid(1000))
            _exit(3);
        struct stat st;
        errno = 0;
        int r = stat(pth(A, "hello"), &st);
        _exit(r < 0 && errno == EACCES ? 0 : 1);
    }
    int status = 0;
    waitpid(c, &status, 0);
    CHECK("no-allow-other-denies-other-user", WIFEXITED(status) && WEXITSTATUS(status) == 0, "status %#x", status);
    // mount(2) of a FUSE file system needs privilege; other users go
    // through the setuid fusermount3
    c = fork();
    if (c == 0) {
        if (setgid(1000) || setuid(1000))
            _exit(3);
        int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
        if (fd < 0)
            _exit(4);
        char opts[128];
        snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=1000,group_id=1000", fd);
        errno = 0;
        int r = mount("fusetest", "/tmp", "fuse.fusetest", MS_NOSUID | MS_NODEV, opts);
        _exit(r < 0 && errno == EPERM ? 0 : 1);
    }
    waitpid(c, &status, 0);
    CHECK("mount-needs-root", WIFEXITED(status) && WEXITSTATUS(status) == 0, "status %#x", status);
}

static void t_clone_fd(void) {
    unsigned long long n = 0;
    stat_value("clonereads", &n);
    CHECK("cloned-device-served", n > 0, "%llu requests read from the cloned descriptor", n);
}

static void t_opcodes_seen(void) {
    char buf[1024];
    ssize_t n = read_file(pth(A, ".stats"), buf, sizeof(buf) - 1);
    if (n < 0) {
        fail("opcodes", "errno %zd", n);
        return;
    }
    buf[n] = '\0';
    char *p = strstr(buf, "ops=");
    if (p)
        p[strcspn(p, "\n")] = '\0';
    info("opcodes", "%s", p ? p + 4 : "?");
}

static int run_all(const char *a, const char *b) {
    A = a;
    B = b;
    mkdir(a, 0755);
    mkdir(b, 0755);
    int fa = do_mount(a);
    if (fa < 0)
        return 2;
    pid_t da = start_daemon(fa, 4, true);
    close(fa);
    int fb = do_mount(b);
    if (fb < 0)
        return 2;
    pid_t db = start_daemon(fb, 1, false);
    close(fb);

    t_basic();
    t_readdir_root();
    t_big();
    t_concurrent();
    t_write();
    t_namespace();
    t_bigdir();
    t_cache();
    t_interrupt();
    t_mmap();
    t_exec();
    t_flock();
    t_forget();
    t_allow_other();
    t_clone_fd();
    t_xattr();
    t_two_mounts();
    t_mountinfo_stopped_daemon(db);
    t_daemon_death(db);
    t_opcodes_seen();

    CHECK("umount", umount(a) == 0, "errno %d", errno);
    int status = 0;
    waitpid(da, &status, 0);
    CHECK("daemon-exit-after-umount", WIFEXITED(status) && WEXITSTATUS(status) == 0, "status %#x", status);
    printf("fusetest-summary: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}

// ===================== bench =====================

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double) t.tv_sec + (double) t.tv_nsec / 1e9;
}

// With ISH_FUSE_REQUEST_TIMEOUT=2 in the emulator's environment: a request
// the daemon never answers aborts the connection.
static int run_abort_timeout(const char *mnt) {
    A = mnt;
    mkdir(mnt, 0755);
    int fd = do_mount(mnt);
    if (fd < 0)
        return 2;
    pid_t d = start_daemon(fd, 2, false);
    close(fd);
    int f = open(pth(mnt, "slow"), O_RDONLY);
    char buf[8];
    double t0 = now_s();
    errno = 0;
    ssize_t n = read(f, buf, sizeof(buf));
    int e = errno;
    double t1 = now_s();
    CHECK("timeout-aborts", n < 0 && e == ECONNABORTED && t1 - t0 < 8, "n=%zd errno %d after %.1fs", n, e, t1 - t0);
    struct stat st;
    errno = 0;
    CHECK("timeout-then-enotconn", stat(pth(mnt, "hello"), &st) < 0 && errno == ENOTCONN, "errno %d", errno);
    close(f);
    CHECK("timeout-umount", umount(mnt) == 0, "errno %d", errno);
    int status = 0;
    waitpid(d, &status, 0);
    CHECK("timeout-daemon-exit", WIFEXITED(status), "status %#x", status);
    return failed != 0;
}

// ===================== races =====================
// Concurrent use of one descriptor that the emulator once got wrong. Each must
// end without an error; under AddressSanitizer, also without a report.
//   clone-race    threads clone one new /dev/fuse descriptor at once: one
//                 wins, the others fail with EINVAL. Then a clone races a
//                 mount naming the descriptor (Linux lets both succeed; the
//                 emulator binds it once). Each time the descriptor is then
//                 closed and a request queued, which visits every descriptor of
//                 the connection (a descriptor bound twice was left there freed).
//   readdir-race  getdents64 in two threads and lseek(0) in a third on one
//                 directory descriptor (the entry buffer was freed twice).

#define CLONE_THREADS 4

struct clone_arg {
    pthread_barrier_t *bar;
    int dev, src;
    const char *mount_at; // mount the descriptor here instead of cloning
    int ok, err;
};

static void *clone_thread(void *p) {
    struct clone_arg *a = p;
    uint32_t src = (uint32_t) a->src;
    char opts[128];
    if (a->mount_at != NULL)
        snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=%u,group_id=%u", a->dev, getuid(), getgid());
    pthread_barrier_wait(a->bar);
    int r = a->mount_at != NULL ? mount("fusetest", a->mount_at, "fuse.fusetest", MS_NOSUID | MS_NODEV, opts)
        : ioctl(a->dev, FUSE_DEV_IOC_CLONE, &src);
    a->ok = r == 0;
    a->err = r == 0 ? 0 : errno;
    return NULL;
}

// One round: threads[0..n) clone dev from src at once (thread 0 mounts it at
// mount_at instead, when given). Returns the number of winners, or -1 when a
// loser failed with something other than EINVAL.
static int clone_round(int src, const char *mount_at, int n) {
    int dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (dev < 0)
        return -1;
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, (unsigned) n);
    pthread_t t[CLONE_THREADS];
    struct clone_arg a[CLONE_THREADS];
    for (int i = 0; i < n; i++) {
        a[i] = (struct clone_arg) {&bar, dev, src, i == 0 ? mount_at : NULL, 0, 0};
        pthread_create(&t[i], NULL, clone_thread, &a[i]);
    }
    int wins = 0, odd = 0;
    for (int i = 0; i < n; i++) {
        pthread_join(t[i], NULL);
        wins += a[i].ok;
        if (!a[i].ok && a[i].err != EINVAL && a[i].err != EBUSY)
            odd++;
    }
    pthread_barrier_destroy(&bar);
    if (wins != 1 || odd) { // more than one is normal for a mount on Linux
        static int shown;
        if (shown++ < 3) {
            printf("info clone-round: %s, %d winner(s):", mount_at != NULL ? "mount and clone" : "clones", wins);
            for (int i = 0; i < n; i++)
                printf(" %s", a[i].ok ? "ok" : strerror(a[i].err));
            printf("\n");
        }
    }
    if (mount_at != NULL && a[0].ok)
        umount2(mount_at, MNT_DETACH);
    close(dev);
    return odd ? -1 : wins;
}

static void t_clone_race(int src, const char *mnt2) {
    struct stat st;
    int bad = 0, rounds = 0;
    for (int r = 0; r < 200; r++, rounds++) {
        int wins = clone_round(src, NULL, CLONE_THREADS);
        if (wins != 1)
            bad++;
        // queues a request: every descriptor of the connection is visited
        if (stat(pth(A, "hello"), &st) != 0)
            bad++;
    }
    CHECK("clone-race", bad == 0, "%d of %d rounds had other than one winner or a failed stat", bad, rounds);
    bad = 0;
    mkdir(mnt2, 0755);
    for (int r = 0; r < 50; r++) {
        int wins = clone_round(src, mnt2, 2);
        if (wins < 1)
            bad++;
        if (stat(pth(A, "hello"), &st) != 0)
            bad++;
    }
    CHECK("clone-mount-race", bad == 0, "%d of 50 rounds had no winner or a failed stat", bad);
}

struct dir_arg {
    int fd;
    bool seeker;
    double until;
    long calls, errors;
};

static void *dir_thread(void *p) {
    struct dir_arg *a = p;
    char buf[512];
    while (now_s() < a->until) {
        long r = a->seeker ? (long) lseek(a->fd, 0, SEEK_SET) : syscall(SYS_getdents64, a->fd, buf, sizeof(buf));
        a->calls++;
        if (r < 0)
            a->errors++;
        else if (r == 0)
            lseek(a->fd, 0, SEEK_SET);
    }
    return NULL;
}

static void t_readdir_race(void) {
    const char *d = pth(A, "racedir");
    mkdir(d, 0755);
    char name[4096];
    for (int i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "%s/a-name-long-enough-to-need-several-buffers-%04d", d, i);
        mknod(name, S_IFREG | 0644, 0);
    }
    int fd = open(d, O_RDONLY | O_DIRECTORY);
    pthread_t t[3];
    struct dir_arg a[3];
    double until = now_s() + 4;
    for (int i = 0; i < 3; i++) {
        a[i] = (struct dir_arg) {fd, i == 2, until, 0, 0};
        pthread_create(&t[i], NULL, dir_thread, &a[i]);
    }
    long calls = 0, errors = 0;
    for (int i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
        calls += a[i].calls;
        errors += a[i].errors;
    }
    close(fd);
    for (int i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "%s/a-name-long-enough-to-need-several-buffers-%04d", d, i);
        unlink(name);
    }
    rmdir(d);
    info("readdir-race", "%ld getdents64 calls, %ld lseek calls", a[0].calls + a[1].calls, a[2].calls);
    CHECK("readdir-race", errors == 0 && a[0].calls > 0 && a[2].calls > 0, "%ld of %ld calls failed", errors, calls);
}

// A mount that no daemon serves, or whose daemon is stuck: unmounting it asks
// the daemon nothing, and so does not wait for it.
static void t_umount_without_daemon(const char *mnt) {
    mkdir(mnt, 0755);
    int fd = do_mount(mnt);
    if (fd < 0) {
        CHECK("umount-without-daemon", 0, "mount: errno %d", errno);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        alarm(10);
        _exit(umount2(mnt, MNT_DETACH) == 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK("umount-without-daemon", WIFEXITED(status) && WEXITSTATUS(status) == 0, "status %#x", status);
    close(fd);
}

static int run_races(const char *mnt, const char *mnt2) {
    A = mnt;
    mkdir(mnt, 0755);
    // A guest root file system may lack the node: make it as root would.
    if (access("/dev/fuse", F_OK) != 0)
        mknod("/dev/fuse", S_IFCHR | 0666, makedev(10, 229));
    t_umount_without_daemon(mnt2);
    int fd = do_mount(mnt);
    if (fd < 0)
        return 2;
    // one polling daemon thread: queued requests wake the pollers
    pid_t d = start_daemon(fd, 1, true);
    t_clone_race(fd, mnt2);
    t_readdir_race();
    close(fd);
    CHECK("races-umount", umount(mnt) == 0, "errno %d", errno);
    int status = 0;
    waitpid(d, &status, 0);
    printf("fusetest-summary: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}

static void *noop_thread(void *p) {
    return p;
}

static int run_pthread_min(void) {
    pthread_t t;
    printf("pthread-min: creating\n");
    int r = pthread_create(&t, NULL, noop_thread, NULL);
    printf("pthread-min: create=%d\n", r);
    if (r == 0)
        pthread_join(t, NULL);
    printf("pthread-min: joined\n");
    return r != 0;
}

static int run_bench(const char *mnt, int iters) {
    A = mnt;
    mkdir(mnt, 0755);
    int fd = do_mount(mnt);
    if (fd < 0)
        return 2;
    pid_t d = start_daemon(fd, 1, false);
    close(fd);
    struct stat st;
    int f = open(pth(mnt, "nocache"), O_RDONLY);
    fstat(f, &st);
    double t0 = now_s();
    for (int i = 0; i < iters; i++)
        fstat(f, &st); // attr timeout 0: one GETATTR each
    double t1 = now_s();
    char c;
    for (int i = 0; i < iters; i++)
        pread(f, &c, 1, 0);
    double t2 = now_s();
    close(f);
    char *buf = malloc(BIG_SIZE);
    double t3 = now_s();
    ssize_t n = read_file(pth(mnt, "big"), buf, BIG_SIZE);
    double t4 = now_s();
    int w = open(pth(mnt, "wbench"), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    double t5 = now_s();
    ssize_t wn = write(w, buf, BIG_SIZE);
    close(w);
    double t6 = now_s();
    printf("bench getattr_us=%.1f read1_us=%.1f seqread_MBps=%.1f seqwrite_MBps=%.1f (n=%zd w=%zd)\n",
            (t1 - t0) / iters * 1e6, (t2 - t1) / iters * 1e6,
            (double) BIG_SIZE / (t4 - t3) / 1e6, (double) BIG_SIZE / (t6 - t5) / 1e6, n, wn);
    free(buf);
    umount(mnt);
    waitpid(d, NULL, 0);
    return 0;
}

// Measurements on an arbitrary mounted filesystem (sshfs, rclone, ...).
static int run_seq(const char *file) {
    int fd = open(file, O_RDONLY);
    if (fd < 0)
        return perror(file), 1;
    char *buf = malloc(128 * 1024);
    double t0 = now_s();
    size_t total = 0;
    ssize_t n;
    while ((n = read(fd, buf, 128 * 1024)) > 0)
        total += (size_t) n;
    double t1 = now_s();
    close(fd);
    printf("seqread bytes=%zu secs=%.3f MBps=%.2f\n", total, t1 - t0, (double) total / (t1 - t0) / 1e6);
    return n < 0;
}

static int run_seqw(const char *file, int mib) {
    int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0)
        return perror(file), 1;
    char *buf = malloc(128 * 1024);
    for (int i = 0; i < 128 * 1024; i++)
        buf[i] = (char) i;
    double t0 = now_s();
    size_t total = 0;
    for (int i = 0; i < mib * 8; i++) {
        ssize_t n = write(fd, buf, 128 * 1024);
        if (n < 0)
            return perror("write"), 1;
        total += (size_t) n;
    }
    int c = close(fd);
    double t1 = now_s();
    printf("seqwrite bytes=%zu secs=%.3f MBps=%.2f close=%d\n", total, t1 - t0, (double) total / (t1 - t0) / 1e6, c);
    return c != 0;
}

static int run_opbench(const char *file, int iters) {
    struct stat st;
    double t0 = now_s();
    for (int i = 0; i < iters; i++)
        stat(file, &st);
    double t1 = now_s();
    int fd = open(file, O_RDONLY);
    if (fd < 0)
        return perror(file), 1;
    char c;
    double t2 = now_s();
    for (int i = 0; i < iters; i++)
        pread(fd, &c, 1, 0);
    double t3 = now_s();
    for (int i = 0; i < iters; i++) {
        int f = open(file, O_RDONLY);
        close(f);
    }
    double t4 = now_s();
    close(fd);
    printf("opbench stat_us=%.1f pread1_us=%.1f openclose_us=%.1f iters=%d\n",
            (t1 - t0) / iters * 1e6, (t3 - t2) / iters * 1e6, (t4 - t3) / iters * 1e6, iters);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "hello")) {
        printf("exec-ok\n");
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "all"))
        return run_all(argv[2], argv[3]);
    if (argc >= 3 && !strcmp(argv[1], "bench"))
        return run_bench(argv[2], argc >= 4 ? atoi(argv[3]) : 2000);
    if (argc >= 4 && !strcmp(argv[1], "races"))
        return run_races(argv[2], argv[3]);
    if (argc >= 3 && !strcmp(argv[1], "abort-timeout"))
        return run_abort_timeout(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "pthread-min"))
        return run_pthread_min();
    if (argc >= 3 && !strcmp(argv[1], "threads"))
        return run_threads_mounted(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "threads-plain"))
        return run_threads_plain(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "seq"))
        return run_seq(argv[2]);
    if (argc >= 4 && !strcmp(argv[1], "seqw"))
        return run_seqw(argv[2], atoi(argv[3]));
    if (argc >= 4 && !strcmp(argv[1], "opbench"))
        return run_opbench(argv[2], atoi(argv[3]));
    fprintf(stderr, "usage: fusetest all <mnt-a> <mnt-b> | bench <mnt> [iters] | hello\n");
    return 2;
}
