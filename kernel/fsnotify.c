// inotify core: watch registry, per-instance event queues and the VFS hooks.
//
// Watches are keyed by guest inode identity, the pair (struct mount *, inode
// number) that fs/inode.c also uses, so two paths to one inode (hard links,
// bind-mounted subtrees of one fakefs) share a watch, as on Linux.
//
// Lock order, outermost first. A lock may only be taken while holding locks
// listed above it:
//
//   caller's VFS locks (fdtable lock in fd_close, none elsewhere)
//   host_target->lock        snapshot of a host-backed directory or file
//   registry_lock            watch registry: inodes, watches, per-mount counts
//   group->lock              event queue of one inotify instance (leaf)
//
//   group->wake_lock -> fd->poll_lock -> poll->lock -> group->lock
//                            (poll_wakeup(); poll_wait() calls inotify_poll()
//                             under poll->lock, which takes group->lock)
//
// While registry_lock or a group lock is held this file never calls into a
// filesystem, never takes mounts_lock or inodes_lock and never wakes pollers:
// filesystem lookups happen before the registry is locked, and wakeups, mount
// releases and host-watch teardown are collected in a struct fsn_after and run
// after it is unlocked. registry_lock is never held while taking
// host_target->lock or group->wake_lock.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/poll.h"
#include "fs/proc.h"
#include "fs/real.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#include "util/list.h"
#include "util/sync.h"

atomic_uint fsnotify_watch_count;
atomic_uint fsnotify_max_queued_events = FSNOTIFY_DEFAULT_MAX_QUEUED_EVENTS;
atomic_uint fsnotify_max_user_instances = FSNOTIFY_DEFAULT_MAX_USER_INSTANCES;
atomic_uint fsnotify_max_user_watches = FSNOTIFY_DEFAULT_MAX_USER_WATCHES;
static atomic_uint group_count;
static atomic_bool dnotify_used; // F_NOTIFY has been, ever
static atomic_uint cookie_counter;
// Changes whenever a cached parent entry of an open file may have become
// stale: any rename or unlink while watches exist, any outside change seen by
// a host backend, and the first watch after a period without watches (when
// namespace changes were not observed).
static atomic_ulong namespace_gen = 1;

static void namespace_changed(void) {
    atomic_fetch_add(&namespace_gen, 1);
}

struct fsnotify_fd_cache {
    unsigned long gen;
    bool has_dir;
    ino_t dir;
    char name[256];
};

// Bits a watch keeps from the mask given to inotify_add_watch().
#define WATCH_KEEP (IN_ALL_EVENTS_ | IN_EXCL_UNLINK_ | IN_ONESHOT_ | IN_RENAMED_WITHIN_)
// Only for F_NOTIFY's DN_RENAME: an entry got another name in the directory.
// Not a bit inotify_add_watch takes.
#define IN_RENAMED_WITHIN_ 0x00010000u
#define EVENT_BITS (IN_ALL_EVENTS_ | IN_RENAMED_WITHIN_)
// Not for a program: the event is from an open file that lost its name, which
// IN_EXCL_UNLINK leaves out.
#define IN_NAME_GONE_ 0x00020000u

// ---------------------------------------------------------------------------
// Data structures

struct fsn_event {
    struct list link;
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t name_len; // strlen(name); 0 when the event has no name
    char name[];
};

struct fsnotify_group {
    atomic_uint refcount;

    // group->lock: the queue
    lock_t lock;
    cond_t cond;
    struct list events;
    unsigned nevents;
    unsigned max_events;
    size_t bytes;
    bool overflow_queued;
    bool dead;
    bool precision_lost; // IN_Q_OVERFLOW already sent for a host watch past the cap
    struct fsn_event *overflow;

    // registry_lock: the watches of this instance
    struct list watches;
    int last_wd;

    // wake_lock: the guest fd, cleared before the fd is freed
    lock_t wake_lock;
    struct fd *fd;

    // F_NOTIFY on a directory: a signal for each event and no queue. The
    // table is the one of the program that asked, to compare with only.
    bool dnotify;
    bool dnotify_multishot; // registry_lock
    struct fdtable *dnotify_table; // dnotify_lock
};

struct fsn_mount {
    struct list link;
    struct mount *mount;
    unsigned inodes;
    unsigned dirs;
};

struct fsn_inode {
    struct list hash_link;
    struct list watches;
    struct fsn_mount *m;
    struct mount *mount; // one mount reference per fsn_inode
    ino_t ino;
    bool isdir;
    bool delete_pending;
    struct fsnotify_host_target *host;
    char *bind_path; // guest path under a bind mount, when added there
};

struct fsn_watch {
    struct list inode_link;
    struct list group_link;
    struct fsnotify_group *group;
    struct fsn_inode *inode;
    int wd;
    uint32_t mask;
};

#define FSN_HASH_SIZE 256
static lock_t registry_lock = LOCK_INITIALIZER;
static struct list inode_hash[FSN_HASH_SIZE];
static struct list fsn_mounts = {&fsn_mounts, &fsn_mounts};

// ---------------------------------------------------------------------------
// Deferred work, run after registry_lock is released.

struct ptrvec {
    void **v;
    unsigned n, cap;
    void *inl[8];
};

static void pv_init(struct ptrvec *p) {
    p->v = p->inl;
    p->n = 0;
    p->cap = sizeof(p->inl) / sizeof(p->inl[0]);
}

static bool pv_push(struct ptrvec *p, void *x) {
    if (p->n == p->cap) {
        unsigned cap = p->cap * 2;
        void **v = malloc(cap * sizeof(*v));
        if (v == NULL)
            return false;
        memcpy(v, p->v, p->n * sizeof(*v));
        if (p->v != p->inl)
            free(p->v);
        p->v = v;
        p->cap = cap;
    }
    p->v[p->n++] = x;
    return true;
}

static void pv_free(struct ptrvec *p) {
    if (p->v != p->inl)
        free(p->v);
}

struct host_refresh {
    struct fsnotify_host_target *target;
    char name[256]; // empty: the target itself
};

struct fsn_after {
    struct ptrvec groups;   // retained; woken then released
    struct ptrvec mounts;   // mount references to drop
    struct ptrvec hosts;    // host targets to stop and release
    struct ptrvec refresh;  // struct host_refresh *, guest changes to record
};

static void after_init(struct fsn_after *a) {
    pv_init(&a->groups);
    pv_init(&a->mounts);
    pv_init(&a->hosts);
    pv_init(&a->refresh);
}

static void group_retain(struct fsnotify_group *g) {
    atomic_fetch_add(&g->refcount, 1);
}

static void group_release(struct fsnotify_group *g) {
    if (atomic_fetch_sub(&g->refcount, 1) != 1)
        return;
    struct fsn_event *e, *tmp;
    list_for_each_entry_safe(&g->events, e, tmp, link) {
        list_remove(&e->link);
        if (e != g->overflow)
            free(e);
    }
    free(g->overflow);
    cond_destroy(&g->cond);
    free(g);
}

static void after_wake(struct fsn_after *a, struct fsnotify_group *g) {
    for (unsigned i = 0; i < a->groups.n; i++)
        if (a->groups.v[i] == g)
            return;
    group_retain(g);
    if (!pv_push(&a->groups, g))
        atomic_fetch_sub(&g->refcount, 1); // cannot reach zero: the caller holds one
}

static void host_target_release(struct fsnotify_host_target *t);
static void host_target_stop(struct fsnotify_host_target *t);
static void host_refresh(struct fsnotify_host_target *t, const char *name);
static void host_target_retain(struct fsnotify_host_target *t);

static void after_run(struct fsn_after *a) {
    for (unsigned i = 0; i < a->refresh.n; i++) {
        struct host_refresh *r = a->refresh.v[i];
        host_refresh(r->target, r->name);
        host_target_release(r->target);
        free(r);
    }
    for (unsigned i = 0; i < a->groups.n; i++) {
        struct fsnotify_group *g = a->groups.v[i];
        lock(&g->wake_lock);
        if (g->fd != NULL && g->dnotify)
            fd_async_note(g->fd, ASYNC_DIRECTORY);
        else if (g->fd != NULL)
            poll_wakeup(g->fd, POLL_READ);
        unlock(&g->wake_lock);
        group_release(g);
    }
    for (unsigned i = 0; i < a->hosts.n; i++) {
        host_target_stop(a->hosts.v[i]);
        host_target_release(a->hosts.v[i]);
    }
    for (unsigned i = 0; i < a->mounts.n; i++)
        mount_release(a->mounts.v[i]);
    pv_free(&a->groups);
    pv_free(&a->mounts);
    pv_free(&a->hosts);
    pv_free(&a->refresh);
}

// ---------------------------------------------------------------------------
// Event queue

static size_t event_record_size(const struct fsn_event *e) {
    if (e->name_len == 0)
        return FSNOTIFY_EVENT_SIZE;
    // Linux pads the name, including its terminator, to a multiple of the
    // fixed header size.
    size_t padded = (e->name_len + 1 + FSNOTIFY_EVENT_SIZE - 1) & ~(size_t) (FSNOTIFY_EVENT_SIZE - 1);
    return FSNOTIFY_EVENT_SIZE + padded;
}

// Must be called with g->lock held.
static void queue_overflow_locked(struct fsnotify_group *g) {
    if (g->overflow_queued || g->overflow == NULL)
        return;
    g->overflow_queued = true;
    list_add_tail(&g->events, &g->overflow->link);
    g->nevents++;
    g->bytes += FSNOTIFY_EVENT_SIZE;
    notify(&g->cond);
}

// Returns true if something was added to the queue.
static bool group_queue(struct fsnotify_group *g, int wd, uint32_t mask,
        uint32_t cookie, const char *name) {
    if (g->dnotify)
        return (mask & EVENT_BITS & ~IN_DELETE_SELF_) != 0; // the watch may be going
    size_t name_len = name ? strlen(name) : 0;
    lock(&g->lock);
    if (g->dead) {
        unlock(&g->lock);
        return false;
    }
    if (g->nevents >= g->max_events) {
        bool was = g->overflow_queued;
        queue_overflow_locked(g);
        unlock(&g->lock);
        return !was;
    }
    // Identical to the newest queued event: merge, as Linux does.
    if (!list_empty(&g->events)) {
        struct fsn_event *last = list_entry(g->events.prev, struct fsn_event, link);
        if (last != g->overflow && last->wd == wd && last->mask == mask &&
                last->cookie == cookie && last->name_len == name_len &&
                (name_len == 0 || memcmp(last->name, name, name_len) == 0)) {
            unlock(&g->lock);
            return false;
        }
    }
    struct fsn_event *e = malloc(sizeof(*e) + name_len + 1);
    if (e == NULL) {
        queue_overflow_locked(g);
        unlock(&g->lock);
        return true;
    }
    e->wd = wd;
    e->mask = mask;
    e->cookie = cookie;
    e->name_len = name_len;
    if (name_len)
        memcpy(e->name, name, name_len);
    e->name[name_len] = '\0';
    list_add_tail(&g->events, &e->link);
    g->nevents++;
    g->bytes += event_record_size(e);
    notify(&g->cond);
    unlock(&g->lock);
    return true;
}

static ssize_t group_read_locked(struct fsnotify_group *g, void *buf, size_t size) {
    char *out = buf;
    size_t used = 0;
    while (!list_empty(&g->events)) {
        struct fsn_event *e = list_first_entry(&g->events, struct fsn_event, link);
        size_t rec = event_record_size(e);
        if (rec > size - used) {
            if (used == 0)
                return _EINVAL;
            break;
        }
        int32_t wd = e->wd;
        uint32_t len = (uint32_t) (rec - FSNOTIFY_EVENT_SIZE);
        memcpy(out + used, &wd, 4);
        memcpy(out + used + 4, &e->mask, 4);
        memcpy(out + used + 8, &e->cookie, 4);
        memcpy(out + used + 12, &len, 4);
        if (len) {
            memset(out + used + FSNOTIFY_EVENT_SIZE, 0, len);
            memcpy(out + used + FSNOTIFY_EVENT_SIZE, e->name, e->name_len);
        }
        used += rec;
        list_remove(&e->link);
        g->nevents--;
        g->bytes -= rec;
        if (e == g->overflow)
            g->overflow_queued = false;
        else
            free(e);
    }
    return used;
}

// The reader holds its own reference to the group, so that the group, its
// lock and its condition variable outlive a close by another thread; a
// reader that is waiting when the group closes returns EBADF. (Through
// read(2) the open file is held for the whole call, so the group cannot
// close under a guest reader; this covers every other caller.)
ssize_t fsnotify_group_read(struct fsnotify_group *g, void *buf, size_t size, bool nonblock) {
    group_retain(g);
    lock(&g->lock);
    ssize_t res;
    for (;;) {
        if (g->dead) {
            res = _EBADF;
            break;
        }
        if (!list_empty(&g->events)) {
            res = group_read_locked(g, buf, size);
            break;
        }
        if (nonblock) {
            res = _EAGAIN;
            break;
        }
        if (wait_for(&g->cond, &g->lock, NULL)) {
            res = _EINTR;
            break;
        }
    }
    unlock(&g->lock);
    group_release(g);
    return res;
}

size_t fsnotify_group_pending_bytes(struct fsnotify_group *g) {
    lock(&g->lock);
    size_t bytes = g->bytes;
    unlock(&g->lock);
    return bytes;
}

unsigned fsnotify_group_pending_events(struct fsnotify_group *g) {
    lock(&g->lock);
    unsigned n = g->nevents;
    unlock(&g->lock);
    return n;
}

uint32_t fsnotify_next_cookie(void) {
    uint32_t c;
    do {
        c = atomic_fetch_add(&cookie_counter, 1) + 1;
    } while (c == 0);
    return c;
}

// ---------------------------------------------------------------------------
// Registry (registry_lock held unless stated otherwise)

static unsigned inode_hash_index(struct mount *mount, ino_t ino) {
    uint64_t h = (uint64_t) (uintptr_t) mount * 0x9e3779b97f4a7c15ull;
    h ^= (uint64_t) ino * 0xc2b2ae3d27d4eb4full;
    return (unsigned) (h >> 32) % FSN_HASH_SIZE;
}

static struct fsn_inode *inode_find(struct mount *mount, ino_t ino) {
    struct list *bucket = &inode_hash[inode_hash_index(mount, ino)];
    if (list_null(bucket))
        return NULL;
    struct fsn_inode *in;
    list_for_each_entry(bucket, in, hash_link) {
        if (in->mount == mount && in->ino == ino)
            return in;
    }
    return NULL;
}

static struct fsn_mount *mount_find_locked(struct mount *mount) {
    struct fsn_mount *m;
    list_for_each_entry(&fsn_mounts, m, link) {
        if (m->mount == mount)
            return m;
    }
    return NULL;
}

static void inode_free_locked(struct fsn_inode *in, struct fsn_after *a) {
    list_remove(&in->hash_link);
    struct fsn_mount *m = in->m;
    m->inodes--;
    if (in->isdir)
        m->dirs--;
    if (m->inodes == 0) {
        list_remove(&m->link);
        free(m);
    }
    if (!pv_push(&a->mounts, in->mount))
        printk("fsnotify: out of memory, leaking a mount reference\n");
    if (in->host != NULL && !pv_push(&a->hosts, in->host))
        printk("fsnotify: out of memory, leaking a host watch\n");
    free(in->bind_path);
    free(in);
}

static void watch_remove_locked(struct fsn_watch *w, bool send_ignored, struct fsn_after *a) {
    if (send_ignored && group_queue(w->group, w->wd, IN_IGNORED_, 0, NULL))
        after_wake(a, w->group);
    list_remove(&w->inode_link);
    list_remove(&w->group_link);
    atomic_fetch_sub(&fsnotify_watch_count, 1);
    struct fsn_inode *in = w->inode;
    free(w);
    if (list_empty(&in->watches))
        inode_free_locked(in, a);
}

static void note_host_refresh(struct fsn_after *a, struct fsn_inode *in, const char *name) {
    if (in->host == NULL)
        return;
    struct host_refresh *r = malloc(sizeof(*r));
    if (r == NULL)
        return;
    r->target = in->host;
    strlcpy(r->name, name ? name : "", sizeof(r->name));
    host_target_retain(r->target);
    if (!pv_push(&a->refresh, r)) {
        // Cannot drop the last reference here: the inode still holds one.
        host_target_release(r->target);
        free(r);
    }
}

// Delivers to every watch on `in` that wants the event. May free `in` (a
// one-shot watch that was the last one).
static void deliver_locked(struct fsn_inode *in, uint32_t mask, uint32_t cookie,
        const char *name, bool from_guest, struct fsn_after *a) {
    // Reads, opens and closes without writing change nothing the host
    // snapshot records (names, ids, sizes, mtime, ctime, links): only other
    // guest events are recorded, so that a read in a watched folder costs no
    // allocation, lock or host stat.
    if (from_guest && (mask & IN_ALL_EVENTS_ & ~(IN_ACCESS_ | IN_OPEN_ | IN_CLOSE_NOWRITE_)))
        note_host_refresh(a, in, name);
    uint32_t ev = mask & EVENT_BITS;
    bool gone = mask & IN_NAME_GONE_;
    mask &= ~IN_NAME_GONE_;
    struct fsn_watch *w, *tmp;
    list_for_each_entry_safe(&in->watches, w, tmp, inode_link) {
        if (!(w->mask & ev) || (gone && (w->mask & IN_EXCL_UNLINK_)))
            continue;
        if (group_queue(w->group, w->wd, mask, cookie, name))
            after_wake(a, w->group);
        if (w->mask & IN_ONESHOT_) {
            // Removing the last watch frees `in`; the loop must not step on.
            bool last = w->inode_link.next == &in->watches;
            watch_remove_locked(w, true, a);
            if (last)
                break;
        }
    }
}

// The inode is gone: IN_DELETE_SELF, then IN_IGNORED for every watch.
// inotify never sets IN_ISDIR on IN_DELETE_SELF or IN_MOVE_SELF.
static void inode_kill_locked(struct fsn_inode *in, struct fsn_after *a) {
    struct mount *mount = in->mount;
    ino_t ino = in->ino;
    deliver_locked(in, IN_DELETE_SELF_, 0, NULL, false, a);
    in = inode_find(mount, ino); // a one-shot watch may have freed it
    if (in == NULL)
        return;
    struct fsn_watch *w, *tmp;
    list_for_each_entry_safe(&in->watches, w, tmp, inode_link) {
        bool last = w->inode_link.next == &in->watches;
        watch_remove_locked(w, true, a);
        if (last)
            break; // `in` has been freed
    }
}

static void deliver_common(struct mount *mount, bool has_dir, ino_t dir, const char *name,
        bool has_ino, ino_t ino, uint32_t mask, uint32_t cookie, bool from_guest) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    struct fsn_inode *in;
    if (has_dir && name != NULL && (in = inode_find(mount, dir)) != NULL)
        deliver_locked(in, mask, cookie, name, from_guest, &a);
    if (has_ino && (in = inode_find(mount, ino)) != NULL)
        deliver_locked(in, mask, cookie, NULL, from_guest, &a);
    unlock(&registry_lock);
    after_run(&a);
}

void fsnotify_deliver(struct mount *mount, bool has_dir, ino_t dir, const char *name,
        bool has_ino, ino_t ino, uint32_t mask, uint32_t cookie) {
    deliver_common(mount, has_dir, dir, name, has_ino, ino, mask, cookie, true);
}

// ---------------------------------------------------------------------------
// Groups and watches

struct fsnotify_group *fsnotify_group_new(void) {
    unsigned n = atomic_fetch_add(&group_count, 1);
    if (n >= atomic_load(&fsnotify_max_user_instances)) {
        atomic_fetch_sub(&group_count, 1);
        return ERR_PTR(_EMFILE);
    }
    struct fsnotify_group *g = calloc(1, sizeof(*g));
    if (g == NULL) {
        atomic_fetch_sub(&group_count, 1);
        return ERR_PTR(_ENOMEM);
    }
    g->overflow = calloc(1, sizeof(*g->overflow));
    if (g->overflow == NULL) {
        free(g);
        atomic_fetch_sub(&group_count, 1);
        return ERR_PTR(_ENOMEM);
    }
    g->overflow->wd = -1;
    g->overflow->mask = IN_Q_OVERFLOW_;
    g->refcount = 1;
    lock_init(&g->lock);
    cond_init(&g->cond);
    list_init(&g->events);
    g->max_events = atomic_load(&fsnotify_max_queued_events);
    list_init(&g->watches);
    lock_init(&g->wake_lock);
    return g;
}

static struct fsn_watch *group_find_wd_locked(struct fsnotify_group *g, int wd);

void fsnotify_group_attach_fd(struct fsnotify_group *g, struct fd *fd) {
    lock(&g->wake_lock);
    g->fd = fd;
    unlock(&g->wake_lock);
}

void fsnotify_group_close(struct fsnotify_group *g) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    struct fsn_watch *w, *tmp;
    list_for_each_entry_safe(&g->watches, w, tmp, group_link)
        watch_remove_locked(w, false, &a);
    unlock(&registry_lock);

    lock(&g->wake_lock);
    g->fd = NULL;
    unlock(&g->wake_lock);

    lock(&g->lock);
    g->dead = true;
    struct fsn_event *e, *etmp;
    list_for_each_entry_safe(&g->events, e, etmp, link) {
        list_remove(&e->link);
        if (e != g->overflow)
            free(e);
    }
    g->nevents = 0;
    g->bytes = 0;
    g->overflow_queued = false;
    notify(&g->cond);
    unlock(&g->lock);

    atomic_fetch_sub(&group_count, 1);
    after_run(&a);
    group_release(g);
}

void fsnotify_group_each(struct fsnotify_group *g,
        void (*show)(void *data, int wd, ino_t ino, uint32_t mask), void *data) {
    lock(&registry_lock);
    struct fsn_watch *w;
    list_for_each_entry(&g->watches, w, group_link)
        show(data, w->wd, w->inode->ino, w->mask);
    unlock(&registry_lock);
}

// fcntl F_NOTIFY: a signal to the owner of a directory's descriptor when
// something in the directory changes. It is a group with one watch, whose
// events go to fs/poll.c instead of a queue.
#define DN_ACCESS_ 0x01
#define DN_MODIFY_ 0x02
#define DN_CREATE_ 0x04
#define DN_DELETE_ 0x08
#define DN_RENAME_ 0x10
#define DN_ATTRIB_ 0x20
#define DN_MULTISHOT_ 0x80000000u

static lock_t dnotify_lock = LOCK_INITIALIZER;

void dnotify_forget(struct fd *fd, struct fdtable *table) {
    if (fd->dnotify == NULL)
        return;
    lock(&dnotify_lock);
    struct fsnotify_group *g = fd->dnotify;
    if (g != NULL && table != NULL && g->dnotify_table != table)
        g = NULL;
    if (g != NULL)
        fd->dnotify = NULL;
    unlock(&dnotify_lock);
    if (g == NULL)
        return;
    fsnotify_group_close(g);
    fd_async_set_directory(fd, -1, false);
}

int dnotify_set(struct fd *fd, int f, uint32_t what) {
    if ((what & ~DN_MULTISHOT_) == 0) {
        dnotify_forget(fd, current->files);
        return 0;
    }
    if (fd->inode == NULL || fd->mount == NULL || is_adhoc_fd(fd))
        return _ENOTDIR;
    struct statbuf stat;
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
    if (!S_ISDIR(stat.mode))
        return _ENOTDIR;
    uint32_t mask = 0;
    if (what & DN_ACCESS_) mask |= IN_ACCESS_;
    if (what & DN_MODIFY_) mask |= IN_MODIFY_;
    if (what & DN_ATTRIB_) mask |= IN_ATTRIB_;
    if (what & DN_CREATE_) mask |= IN_CREATE_ | IN_MOVED_TO_;
    if (what & DN_DELETE_) mask |= IN_DELETE_ | IN_MOVED_FROM_;
    if (what & DN_RENAME_) mask |= IN_RENAMED_WITHIN_;

    // The program that asks, unless the descriptor has an owner.
    fd_owner_set(fd, current->tgid, false, false);
    err = fd_async_set_directory(fd, f, true);
    if (err < 0)
        return err;
    lock(&dnotify_lock);
    struct fsnotify_group *g = fd->dnotify;
    if (g == NULL) {
        g = fsnotify_group_new();
        if (!IS_ERR(g)) {
            g->dnotify = true;
            g->fd = fd;
            fd->dnotify = g;
            atomic_store(&dnotify_used, true);
        }
    }
    if (IS_ERR(g)) {
        unlock(&dnotify_lock);
        fd_async_set_directory(fd, f, false);
        return PTR_ERR(g);
    }
    g->dnotify_table = current->files;
    // Asked again, it adds to what was asked before, as on Linux.
    mount_retain(fd->inode->mount);
    int wd = fsnotify_group_add_watch(g, fd->inode->mount, fd->inode->number, true, mask | IN_MASK_ADD_, NULL);
    lock(&registry_lock);
    struct fsn_watch *w = wd > 0 ? group_find_wd_locked(g, wd) : NULL;
    if (w != NULL) {
        // Without DN_MULTISHOT one signal is all.
        if (what & DN_MULTISHOT_)
            g->dnotify_multishot = true;
        w->mask = g->dnotify_multishot ? w->mask & ~IN_ONESHOT_ : w->mask | IN_ONESHOT_;
    }
    unlock(&registry_lock);
    unlock(&dnotify_lock);
    return wd < 0 ? wd : 0;
}

static struct fsn_watch *group_find_wd_locked(struct fsnotify_group *g, int wd) {
    struct fsn_watch *w;
    list_for_each_entry(&g->watches, w, group_link) {
        if (w->wd == wd)
            return w;
    }
    return NULL;
}

static int group_alloc_wd_locked(struct fsnotify_group *g) {
    // Cyclic, like Linux's idr_alloc_cyclic(): a removed wd is not handed out
    // again until the counter wraps.
    for (;;) {
        int wd = g->last_wd >= INT_MAX - 1 ? 1 : g->last_wd + 1;
        g->last_wd = wd;
        if (group_find_wd_locked(g, wd) == NULL)
            return wd;
    }
}

static struct fsnotify_host_target *host_target_new(const char *host_path, bool isdir,
        struct mount *mount, ino_t ino);
enum host_start { HOST_WATCHED, HOST_POLLED, HOST_NOT_STARTED };
static enum host_start host_target_start(struct fsnotify_host_target *t);
static void group_precision_lost(struct fsnotify_group *g);

int fsnotify_group_add_watch(struct fsnotify_group *g, struct mount *mount,
        ino_t ino, bool isdir, uint32_t mask, const char *host_path) {
    struct fsn_after a;
    after_init(&a);
    int result;
    bool keep_mount = false;
    bool want_host = false;

    // Released last, so that the end of a mount unmounted meanwhile is seen
    // after the new watch was counted.
    mount_retain(mount);
    lock(&registry_lock);
    struct fsn_inode *in = inode_find(mount, ino);
    if (in != NULL) {
        struct fsn_watch *w;
        list_for_each_entry(&in->watches, w, inode_link) {
            if (w->group != g)
                continue;
            if (mask & IN_MASK_CREATE_) {
                result = _EEXIST;
            } else {
                if (mask & IN_MASK_ADD_)
                    w->mask |= mask & WATCH_KEEP;
                else
                    w->mask = mask & WATCH_KEEP;
                result = w->wd;
            }
            goto out;
        }
    }
    if (atomic_load(&fsnotify_watch_count) >= atomic_load(&fsnotify_max_user_watches)) {
        result = _ENOSPC;
        goto out;
    }
    struct fsn_watch *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        result = _ENOMEM;
        goto out;
    }
    if (in == NULL) {
        struct fsn_mount *m = mount_find_locked(mount);
        if (m == NULL) {
            m = calloc(1, sizeof(*m));
            if (m == NULL) {
                free(w);
                result = _ENOMEM;
                goto out;
            }
            m->mount = mount;
            list_add_tail(&fsn_mounts, &m->link);
        }
        in = calloc(1, sizeof(*in));
        if (in == NULL) {
            if (m->inodes == 0) {
                list_remove(&m->link);
                free(m);
            }
            free(w);
            result = _ENOMEM;
            goto out;
        }
        struct list *bucket = &inode_hash[inode_hash_index(mount, ino)];
        if (list_null(bucket))
            list_init(bucket);
        list_add(bucket, &in->hash_link);
        list_init(&in->watches);
        in->m = m;
        in->mount = mount;
        in->ino = ino;
        in->isdir = isdir;
        m->inodes++;
        if (isdir)
            m->dirs++;
        keep_mount = true;
    }
    // Watched so far only by F_NOTIFY, which gives no host path.
    want_host = host_path != NULL && in->host == NULL;
    w->group = g;
    w->inode = in;
    w->wd = group_alloc_wd_locked(g);
    w->mask = mask & WATCH_KEEP;
    list_add_tail(&in->watches, &w->inode_link);
    list_add_tail(&g->watches, &w->group_link);
    if (atomic_fetch_add(&fsnotify_watch_count, 1) == 0)
        namespace_changed();
    result = w->wd;
out:
    unlock(&registry_lock);
    if (!keep_mount)
        mount_release(mount);
    after_run(&a);

    if (want_host && result > 0) {
        // Host calls happen outside the registry lock. The backend is started
        // first; reports that arrive before the target is attached are keyed
        // by (mount, ino) and therefore harmless.
        // Past the cap with timed comparisons off, the object reports guest
        // changes only: no descriptor, no snapshot.
        bool over = atomic_load(&fsnotify_stats.host_watched) >= atomic_load(&fsnotify_max_host_watches);
        struct fsnotify_host_target *t = NULL;
        if (over && atomic_load(&fsnotify_host_poll_ms) == 0)
            group_precision_lost(g);
        else
            t = host_target_new(host_path, isdir, mount, ino);
        enum host_start how = t != NULL ? host_target_start(t) : HOST_WATCHED;
        if (how != HOST_WATCHED)
            group_precision_lost(g);
        if (how == HOST_NOT_STARTED) {
            host_target_stop(t);
            host_target_release(t);
            t = NULL;
        }
        if (t != NULL) {
            lock(&registry_lock);
            in = inode_find(mount, ino);
            bool attached = in != NULL && in->host == NULL;
            if (attached)
                in->host = t;
            unlock(&registry_lock);
            if (!attached) {
                host_target_stop(t);
                host_target_release(t);
            }
        }
    }
    mount_release(mount);
    return result;
}

void fsnotify_note_bind_path(struct mount *mount, ino_t ino, const char *guest_path) {
    char *copy = strdup(guest_path);
    lock(&registry_lock);
    struct fsn_inode *in = inode_find(mount, ino);
    if (in != NULL && in->bind_path == NULL && copy != NULL) {
        in->bind_path = copy;
        copy = NULL;
    }
    unlock(&registry_lock);
    free(copy);
}

void fsnotify_bind_unmounted(const char *point) {
    size_t len = strlen(point);
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    for (unsigned b = 0; b < FSN_HASH_SIZE; b++) {
        struct list *bucket = &inode_hash[b];
        if (list_null(bucket))
            continue;
        struct fsn_inode *in, *next;
        list_for_each_entry_safe(bucket, in, next, hash_link) {
            const char *p = in->bind_path;
            if (p == NULL || strncmp(p, point, len) != 0 || (p[len] != '\0' && p[len] != '/'))
                continue;
            // IN_UNMOUNT goes to every watch whatever its mask; removing the
            // last watch frees the inode.
            struct fsn_watch *w, *tmp;
            list_for_each_entry_safe(&in->watches, w, tmp, inode_link) {
                if (group_queue(w->group, w->wd, IN_UNMOUNT_, 0, NULL))
                    after_wake(&a, w->group);
                bool last = w->inode_link.next == &in->watches;
                watch_remove_locked(w, true, &a);
                if (last)
                    break;
            }
        }
    }
    unlock(&registry_lock);
    after_run(&a);
}

unsigned fsnotify_mount_watch_refs(struct mount *mount) {
    lock(&registry_lock);
    struct fsn_mount *m = mount_find_locked(mount);
    unsigned refs = m != NULL ? m->inodes : 0;
    unlock(&registry_lock);
    return refs;
}

void fsnotify_mount_unmounting(struct mount *mount) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    for (unsigned b = 0; b < FSN_HASH_SIZE; b++) {
        struct list *bucket = &inode_hash[b];
        if (list_null(bucket))
            continue;
        struct fsn_inode *in, *next;
        list_for_each_entry_safe(bucket, in, next, hash_link) {
            if (in->mount != mount)
                continue;
            // As in fsnotify_bind_unmounted: IN_UNMOUNT whatever the mask,
            // then IN_IGNORED; removing the last watch frees the inode.
            struct fsn_watch *w, *tmp;
            list_for_each_entry_safe(&in->watches, w, tmp, inode_link) {
                if (group_queue(w->group, w->wd, IN_UNMOUNT_, 0, NULL))
                    after_wake(&a, w->group);
                bool last = w->inode_link.next == &in->watches;
                watch_remove_locked(w, true, &a);
                if (last)
                    break;
            }
        }
    }
    unlock(&registry_lock);
    after_run(&a);
}

int fsnotify_group_rm_watch(struct fsnotify_group *g, int wd) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    struct fsn_watch *w = group_find_wd_locked(g, wd);
    if (w != NULL)
        watch_remove_locked(w, true, &a);
    unlock(&registry_lock);
    after_run(&a);
    return w != NULL ? 0 : _EINVAL;
}

// ---------------------------------------------------------------------------
// VFS hooks

static bool mount_watched(struct mount *mount, bool *has_dirs) {
    lock(&registry_lock);
    struct fsn_mount *m = mount_find_locked(mount);
    bool watched = m != NULL;
    if (has_dirs != NULL)
        *has_dirs = m != NULL && m->dirs > 0;
    unlock(&registry_lock);
    return watched;
}

static void lookup_parent(struct mount *mount, const char *path, struct fsnotify_obj *obj) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return; // the root of the mount: its parent is in another mount
    size_t name_len = strlen(slash + 1);
    if (name_len >= sizeof(obj->name))
        return;
    memcpy(obj->name, slash + 1, name_len + 1);
    char parent[MAX_PATH];
    size_t parent_len = slash - path;
    if (parent_len >= sizeof(parent))
        return;
    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    struct statbuf st;
    if (mount->fs->stat(mount, parent, &st) == 0 && S_ISDIR(st.mode)) {
        obj->has_dir = true;
        obj->dir = st.inode;
    }
}

static void obj_clear(struct fsnotify_obj *obj) {
    obj->mount = NULL;
    obj->has_dir = obj->has_ino = obj->isdir = false;
    obj->dir = obj->ino = 0;
    obj->nlink = 0;
    obj->name[0] = '\0';
}

void fsnotify_lookup(struct mount *mount, const char *path, struct fsnotify_obj *obj) {
    obj_clear(obj);
    // Taken first: a rename after it makes the result unusable for the cache.
    obj->gen = atomic_load(&namespace_gen);
    if (!mount_watched(mount, NULL))
        return;
    obj->mount = mount;
    struct statbuf st;
    if (mount->fs->stat(mount, path, &st) == 0) {
        obj->has_ino = true;
        obj->ino = st.inode;
        obj->isdir = S_ISDIR(st.mode);
        obj->nlink = st.nlink;
    }
    lookup_parent(mount, path, obj);
}

static uint32_t isdir_bit(bool isdir) {
    return isdir ? IN_ISDIR_ : 0;
}

void fsnotify_created(struct mount *mount, const char *path) {
    struct fsnotify_obj obj;
    fsnotify_lookup(mount, path, &obj);
    if (obj.mount == NULL || !obj.has_dir)
        return;
    deliver_common(mount, true, obj.dir, obj.name, false, 0,
            IN_CREATE_ | isdir_bit(obj.isdir), 0, true);
}

static void fd_cache_store(struct fd *fd, unsigned long gen, const struct fsnotify_obj *obj);

void fsnotify_opened(const struct fsnotify_obj *before, struct fd *fd) {
    if (before->mount == NULL)
        return;
    if (!before->has_ino && before->has_dir)
        deliver_common(before->mount, true, before->dir, before->name, false, 0, IN_CREATE_, 0, true);
    if (before->has_dir && fd->inode != NULL && fd->inode->mount == before->mount)
        fd_cache_store(fd, before->gen, before);
}

void fsnotify_path_changed(struct mount *mount, const char *path, uint32_t mask) {
    struct fsnotify_obj obj;
    fsnotify_lookup(mount, path, &obj);
    if (obj.mount == NULL)
        return;
    deliver_common(mount, obj.has_dir, obj.dir, obj.name, obj.has_ino, obj.ino,
            mask | isdir_bit(obj.isdir), 0, true);
}

void fsnotify_linked(const struct fsnotify_obj *src, struct mount *mount, const char *dst_path) {
    if (src->mount == NULL)
        return;
    if (src->has_ino)
        deliver_common(src->mount, false, 0, NULL, true, src->ino,
                IN_ATTRIB_ | isdir_bit(src->isdir), 0, true);
    fsnotify_created(mount, dst_path);
}

// The last link of an inode is gone. Linux reports IN_DELETE_SELF when the
// inode is finally released, so it waits for open files to be closed.
static void inode_dead(struct mount *mount, ino_t ino) {
    lock(&registry_lock);
    struct fsn_inode *in = inode_find(mount, ino);
    if (in != NULL)
        in->delete_pending = true;
    unlock(&registry_lock);
    if (in == NULL)
        return;
    if (inode_in_use(mount, ino))
        return; // fsnotify_inode_released() finishes it
    fsnotify_inode_released(mount, ino);
}

void fsnotify_inode_released(struct mount *mount, ino_t ino) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    struct fsn_inode *in = inode_find(mount, ino);
    if (in != NULL && in->delete_pending)
        inode_kill_locked(in, &a);
    unlock(&registry_lock);
    after_run(&a);
}

void fsnotify_unlinked(const struct fsnotify_obj *before) {
    namespace_changed();
    if (before->mount == NULL)
        return;
    struct mount *mount = before->mount;
    uint32_t isdir = isdir_bit(before->isdir);
    // Linux order: the link-count change, the inode's own removal (unless it
    // is still open), then the entry's removal from the parent directory.
    if (before->has_ino && !before->isdir)
        deliver_common(mount, false, 0, NULL, true, before->ino, IN_ATTRIB_, 0, true);
    if (before->has_ino && before->has_dir && !before->isdir)
        inode_name_gone(mount, before->ino, before->dir, before->name);
    if (before->has_ino && (before->isdir || before->nlink <= 1))
        inode_dead(mount, before->ino);
    if (before->has_dir)
        deliver_common(mount, true, before->dir, before->name, false, 0, IN_DELETE_ | isdir, 0, true);
}

void fsnotify_renamed(const struct fsnotify_obj *src, const struct fsnotify_obj *dst) {
    namespace_changed();
    if (src->mount == NULL)
        return;
    struct mount *mount = src->mount;
    if (src->has_ino && dst->has_ino && src->ino == dst->ino)
        return; // two links to one inode: rename(2) does nothing
    uint32_t isdir = isdir_bit(src->isdir);
    uint32_t cookie = fsnotify_next_cookie();
    if (src->has_dir)
        deliver_common(mount, true, src->dir, src->name, false, 0, IN_MOVED_FROM_ | isdir, cookie, true);
    if (dst->has_dir)
        deliver_common(mount, true, dst->dir, dst->name, false, 0, IN_MOVED_TO_ | isdir, cookie, true);
    if (src->has_dir && dst->has_dir && src->dir == dst->dir && atomic_load(&dnotify_used))
        deliver_common(mount, true, src->dir, src->name, false, 0, IN_RENAMED_WITHIN_ | isdir, cookie, true);
    if (dst->has_ino)
        deliver_common(mount, false, 0, NULL, true, dst->ino, IN_ATTRIB_ | isdir_bit(dst->isdir), 0, true);
    if (src->has_ino)
        deliver_common(mount, false, 0, NULL, true, src->ino, IN_MOVE_SELF_, 0, true);
    if (dst->has_ino && dst->has_dir && !dst->isdir)
        inode_name_gone(mount, dst->ino, dst->dir, dst->name);
    if (dst->has_ino && (dst->isdir || dst->nlink <= 1))
        inode_dead(mount, dst->ino);
}

void fsnotify_fd_event(struct fd *fd, uint32_t mask) {
    if (fd->inode == NULL || fd->mount == NULL || is_adhoc_fd(fd))
        return;
    struct mount *mount = fd->inode->mount;
    ino_t ino = fd->inode->number;
    bool dirs;
    if (!mount_watched(mount, &dirs))
        return;
    struct fsnotify_obj obj;
    obj_clear(&obj);
    if (dirs && mount == fd->mount && mount->fs->getpath != NULL) {
        unsigned long gen = atomic_load(&namespace_gen);
        // The cache is read and written under registry_lock: descriptors are
        // shared between threads and processes.
        lock(&registry_lock);
        struct fsnotify_fd_cache *c = fd->fsnotify_cache;
        bool hit = c != NULL && c->gen == gen;
        if (hit) {
            obj.has_dir = c->has_dir;
            obj.dir = c->dir;
            memcpy(obj.name, c->name, sizeof(obj.name));
        }
        unlock(&registry_lock);
        if (!hit) {
            // Find the entry that names this file now.
            char path[MAX_PATH + 1];
            struct statbuf st;
            if (mount->fs->getpath(fd, path) == 0 &&
                    mount->fs->stat(mount, path, &st) == 0 && st.inode == ino)
                lookup_parent(mount, path, &obj);
            fd_cache_store(fd, gen, &obj);
        }
        // A file that lost its name while open is still told of under it, as
        // on Linux.
        struct gone_name name;
        if (!obj.has_dir && !S_ISDIR(fd->type) && inode_gone_name(fd->inode, &name)) {
            obj.has_dir = true;
            obj.dir = name.dir;
            strlcpy(obj.name, name.name, sizeof(obj.name));
            mask |= IN_NAME_GONE_;
        }
    }
    deliver_common(mount, obj.has_dir, obj.dir, obj.name, true, ino,
            mask | isdir_bit(S_ISDIR(fd->type)), 0, true);
}

static const char *host_backend_name(void);

// Remembers where fd was found at namespace generation gen, unless the
// namespace changed meanwhile.
static void fd_cache_store(struct fd *fd, unsigned long gen, const struct fsnotify_obj *obj) {
    struct fsnotify_fd_cache *fresh = NULL;
    lock(&registry_lock);
    bool need = fd->fsnotify_cache == NULL;
    unlock(&registry_lock);
    if (need)
        fresh = malloc(sizeof(*fresh));
    lock(&registry_lock);
    if (fd->fsnotify_cache == NULL && fresh != NULL) {
        fd->fsnotify_cache = fresh;
        fresh = NULL;
    }
    struct fsnotify_fd_cache *c = fd->fsnotify_cache;
    if (c != NULL && atomic_load(&namespace_gen) == gen) {
        c->gen = gen;
        c->has_dir = obj->has_dir;
        c->dir = obj->dir;
        memcpy(c->name, obj->name, sizeof(c->name));
    }
    unlock(&registry_lock);
    free(fresh);
}

// ---------------------------------------------------------------------------
// /proc/sys/fs/inotify. The tables live here while inotify is the only
// /proc/sys user; fs/proc/root.c links them in as "sys".

static atomic_uint *limit_for(struct proc_entry *entry) {
    const char *name = entry->meta->name;
    if (strcmp(name, "max_queued_events") == 0)
        return &fsnotify_max_queued_events;
    if (strcmp(name, "max_user_instances") == 0)
        return &fsnotify_max_user_instances;
    if (strcmp(name, "max_host_watches") == 0)
        return &fsnotify_max_host_watches;
    if (strcmp(name, "host_poll_ms") == 0)
        return &fsnotify_host_poll_ms;
    return &fsnotify_max_user_watches;
}

// Termios-specific: what watching costs.
static int stats_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct fsnotify_stats *s = &fsnotify_stats;
    proc_printf(buf, "watches %u\n", atomic_load(&fsnotify_watch_count));
    proc_printf(buf, "instances %u\n", atomic_load(&group_count));
    proc_printf(buf, "host_backend %s\n", host_backend_name());
    proc_printf(buf, "host_suspended %d\n", fsnotify_host_suspended());
    proc_printf(buf, "host_watched %lu\n", atomic_load(&s->host_watched));
    proc_printf(buf, "host_polled %lu\n", atomic_load(&s->host_polled));
    proc_printf(buf, "host_reports %lu\n", atomic_load(&s->host_reports));
    proc_printf(buf, "host_comparisons %lu\n", atomic_load(&s->host_comparisons));
    proc_printf(buf, "host_wakeups %lu\n", atomic_load(&s->host_wakeups));
    proc_printf(buf, "host_events %lu\n", atomic_load(&s->host_events));
    proc_printf(buf, "overflows %lu\n", atomic_load(&s->overflows));
    proc_printf(buf, "resyncs %lu\n", atomic_load(&s->resyncs));
    return 0;
}

static int limit_show(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%u\n", atomic_load(limit_for(entry)));
    return 0;
}

static ssize_t limit_write(struct proc_entry *entry, struct proc_data *buf, off_t UNUSED(off)) {
    char text[32];
    size_t n = buf->size < sizeof(text) - 1 ? buf->size : sizeof(text) - 1;
    memcpy(text, buf->data, n);
    text[n] = '\0';
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    while (*end == '\n' || *end == ' ')
        end++;
    if (end == text || *end != '\0' || errno != 0 || value > INT_MAX || text[0] == '-')
        return _EINVAL;
    atomic_uint *limit = limit_for(entry);
    if (limit == &fsnotify_max_host_watches && value > atomic_load(&fsnotify_host_watch_ceiling))
        return _EINVAL;
    // A short interval would make the worker rescan without sleeping.
    if (limit == &fsnotify_host_poll_ms && value != 0 && value < 1000)
        return _EINVAL;
    atomic_store(limit, (unsigned) value);
    return buf->size;
}

// Listed in /proc/sys/fs by fs/proc/sys.c.
struct proc_children proc_sys_fs_inotify_children = PROC_CHILDREN({
    {"max_queued_events", S_IFREG | 0644, .show = limit_show, .pwrite = limit_write},
    {"max_user_instances", S_IFREG | 0644, .show = limit_show, .pwrite = limit_write},
    {"max_user_watches", S_IFREG | 0644, .show = limit_show, .pwrite = limit_write},
    // Termios-specific, not in Linux.
    {"max_host_watches", S_IFREG | 0644, .show = limit_show, .pwrite = limit_write},
    {"host_poll_ms", S_IFREG | 0644, .show = limit_show, .pwrite = limit_write},
    {"stats", .show = stats_show},
});

// ---------------------------------------------------------------------------
// Host changes: snapshots of host-backed directories and files, compared when
// a backend reports that something may have changed.
//
// Everything that does not depend on the host API lives here, so every
// backend gets the same behaviour and the unit tests can drive it with a fake
// backend:
//  - Coalescing. Reports only mark a target dirty. A worker thread compares
//    a target once the reports for it have been quiet for the settle time,
//    and at the latest the maximum delay after the first report.
//  - A cap on host watches. Each watched host object costs a descriptor; past
//    fsnotify_max_host_watches (or when the backend refuses) a target is
//    compared on a timer instead, by path, without a descriptor, and its
//    watchers get IN_Q_OVERFLOW so that they rescan.
//  - Suspension. While suspended, reports are only counted; on resume every
//    target is compared once.
//  - Counters for /proc/sys/fs/inotify/stats.
//
// Lock order: host_target->lock, then host_lock (the worker's list and
// times); registry_lock may be taken under either, never the other way.

struct snap_entry {
    char *name;
    uint64_t ino;
    uint32_t mode;
    int64_t size;
    struct timespec mtime, ctime;
    uint64_t nlink;
};

struct fsnotify_host_target {
    atomic_uint refcount;
    lock_t lock; // snapshot, handle, stopped
    const struct fsnotify_host_backend *backend;
    void *handle;          // backend handle; NULL when polled
    int host_fd;           // -1 when polled
    char *host_path;
    bool isdir;
    bool stopped;
    struct mount *mount;   // identity only; the fsn_inode holds the reference
    ino_t ino;
    struct snap_entry *entries; // sorted by name (directories)
    size_t nentries;
    struct snap_entry self;

    // host_lock
    struct list link;
    bool polled;
    bool dirty;
    uint64_t first_dirty_ms, last_dirty_ms, next_poll_ms;
};

atomic_uint fsnotify_max_host_watches = FSNOTIFY_DEFAULT_MAX_HOST_WATCHES;
atomic_uint fsnotify_host_watch_ceiling = FSNOTIFY_HOST_WATCH_CEILING;
atomic_uint fsnotify_host_settle_ms = FSNOTIFY_DEFAULT_HOST_SETTLE_MS;
atomic_uint fsnotify_host_max_delay_ms = FSNOTIFY_DEFAULT_HOST_MAX_DELAY_MS;
atomic_uint fsnotify_host_poll_ms = FSNOTIFY_DEFAULT_HOST_POLL_MS;
struct fsnotify_stats fsnotify_stats;

static const struct fsnotify_host_backend *host_backend;
static bool host_backend_checked;
static lock_t host_lock = LOCK_INITIALIZER;
static cond_t host_cond;
static struct list host_targets = {&host_targets, &host_targets};
static bool host_worker_started;
static bool host_suspended;

// host_cond is notified by reports and by suspension even before the first
// target starts the worker, so it is ready from load time.
__attribute__((constructor)) static void host_cond_init(void) {
    cond_init(&host_cond);
}

void fsnotify_set_host_backend(const struct fsnotify_host_backend *backend) {
    lock(&host_lock);
    host_backend = backend;
    host_backend_checked = true;
    unlock(&host_lock);
}

static const struct fsnotify_host_backend *get_host_backend(void) {
    lock(&host_lock);
    if (!host_backend_checked) {
        host_backend_checked = true;
#if defined(__linux__)
        const char *env = getenv("ISH_FSNOTIFY_HOST");
        if (env != NULL && strcmp(env, "1") == 0)
            host_backend = &fsnotify_linux_backend;
#endif
    }
    const struct fsnotify_host_backend *b = host_backend;
    unlock(&host_lock);
    return b;
}

static const char *host_backend_name(void) {
    lock(&host_lock);
    const char *name = host_backend != NULL ? host_backend->name : "none";
    unlock(&host_lock);
    return name;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct timespec stat_mtime(const struct stat *st) {
#if defined(__APPLE__)
    return st->st_mtimespec;
#else
    return st->st_mtim;
#endif
}

static struct timespec stat_ctime(const struct stat *st) {
#if defined(__APPLE__)
    return st->st_ctimespec;
#else
    return st->st_ctim;
#endif
}

static void snap_fill(struct snap_entry *e, const struct stat *st) {
    e->ino = st->st_ino;
    e->mode = st->st_mode;
    e->size = st->st_size;
    e->mtime = stat_mtime(st);
    e->ctime = stat_ctime(st);
    e->nlink = st->st_nlink;
}

static int snap_cmp(const void *a, const void *b) {
    return strcmp(((const struct snap_entry *) a)->name, ((const struct snap_entry *) b)->name);
}

static void snap_free(struct snap_entry *entries, size_t n) {
    for (size_t i = 0; i < n; i++)
        free(entries[i].name);
    free(entries);
}

// Reads the directory into a sorted array. Returns false on failure.
static bool snap_scan(int dir_fd, struct snap_entry **out, size_t *out_n) {
    int fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    DIR *dir = fdopendir(fd);
    if (dir == NULL) {
        close(fd);
        return false;
    }
    struct snap_entry *entries = NULL;
    size_t n = 0, cap = 0;
    struct dirent *d;
    while ((d = readdir(dir)) != NULL) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)
            continue;
        struct stat st;
        if (fstatat(dir_fd, d->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
            continue;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 32;
            struct snap_entry *ne = realloc(entries, ncap * sizeof(*ne));
            if (ne == NULL)
                break;
            entries = ne;
            cap = ncap;
        }
        entries[n].name = strdup(d->d_name);
        if (entries[n].name == NULL)
            break;
        snap_fill(&entries[n], &st);
        n++;
    }
    closedir(dir);
    if (n > 1)
        qsort(entries, n, sizeof(*entries), snap_cmp);
    *out = entries;
    *out_n = n;
    return true;
}

static struct snap_entry *snap_find(struct fsnotify_host_target *t, const char *name) {
    if (t->nentries == 0)
        return NULL;
    struct snap_entry key = {.name = (char *) name};
    return bsearch(&key, t->entries, t->nentries, sizeof(key), snap_cmp);
}

void fsnotify_host_target_retain(struct fsnotify_host_target *t) {
    atomic_fetch_add(&t->refcount, 1);
}

void fsnotify_host_target_release(struct fsnotify_host_target *t) {
    if (atomic_fetch_sub(&t->refcount, 1) != 1)
        return;
    if (t->host_fd >= 0)
        close(t->host_fd);
    snap_free(t->entries, t->nentries);
    free(t->host_path);
    free(t);
}

static void host_target_retain(struct fsnotify_host_target *t) {
    fsnotify_host_target_retain(t);
}

static void host_target_release(struct fsnotify_host_target *t) {
    fsnotify_host_target_release(t);
}

const char *fsnotify_host_target_path(struct fsnotify_host_target *t) {
    return t->host_path;
}

// Opens the watched object: for events only where the host allows that, so
// that the descriptor does not keep a removable volume busy.
static int host_open(const char *path, bool isdir) {
    int flags = O_CLOEXEC | (isdir ? O_DIRECTORY : 0);
#if defined(O_EVTONLY)
    flags |= O_EVTONLY;
#else
    flags |= O_RDONLY;
#endif
    return open(path, flags);
}

static void *host_worker_main(void *arg);

static struct fsnotify_host_target *host_target_new(const char *host_path, bool isdir,
        struct mount *mount, ino_t ino) {
    const struct fsnotify_host_backend *backend = get_host_backend();
    if (backend == NULL)
        return NULL;
    int fd = host_open(host_path, isdir);
    if (fd < 0)
        return NULL;
    struct fsnotify_host_target *t = calloc(1, sizeof(*t));
    char *path = strdup(host_path);
    if (t == NULL || path == NULL) {
        free(t);
        free(path);
        close(fd);
        return NULL;
    }
    t->refcount = 1;
    lock_init(&t->lock);
    t->backend = backend;
    t->host_fd = fd;
    t->host_path = path;
    t->isdir = isdir;
    t->mount = mount;
    t->ino = ino;
    list_init(&t->link);
    struct stat st;
    if (fstat(fd, &st) == 0)
        snap_fill(&t->self, &st);
    if (isdir && !snap_scan(fd, &t->entries, &t->nentries)) {
        t->entries = NULL;
        t->nentries = 0;
    }
    return t;
}

// Every group watching (mount, ino) gets IN_Q_OVERFLOW: precision was lost
// and the watcher should rescan.
static void overflow_watchers(struct mount *mount, ino_t ino) {
    struct fsn_after a;
    after_init(&a);
    lock(&registry_lock);
    struct fsn_inode *in = inode_find(mount, ino);
    if (in != NULL) {
        struct fsn_watch *w;
        list_for_each_entry(&in->watches, w, inode_link) {
            lock(&w->group->lock);
            bool was = w->group->overflow_queued || w->group->dead;
            if (!was)
                queue_overflow_locked(w->group);
            unlock(&w->group->lock);
            if (!was)
                after_wake(&a, w->group);
        }
    }
    unlock(&registry_lock);
    if (a.groups.n > 0)
        atomic_fetch_add(&fsnotify_stats.overflows, 1);
    after_run(&a);
}

// Hands the target to the backend, or to the poll timer when the cap is
// reached or the backend refuses it.
// Tells a watcher once that some of its host objects report late or only
// guest changes, so that it rescans (IN_Q_OVERFLOW): once per instance, not
// per watch, or a recursive watcher would rescan for every directory.
static void group_precision_lost(struct fsnotify_group *g) {
    lock(&g->lock);
    bool send = !g->precision_lost && !g->dead;
    if (send) {
        g->precision_lost = true;
        queue_overflow_locked(g);
        atomic_fetch_add(&fsnotify_stats.overflows, 1);
    }
    unlock(&g->lock);
    if (send) {
        lock(&g->wake_lock);
        if (g->fd != NULL)
            poll_wakeup(g->fd, POLL_READ);
        unlock(&g->wake_lock);
    }
}

static enum host_start host_target_start(struct fsnotify_host_target *t) {
    bool poll = atomic_load(&fsnotify_stats.host_watched) >= atomic_load(&fsnotify_max_host_watches);
    void *handle = poll ? NULL : t->backend->watch(t->host_fd, t->isdir, t);
    if (handle == NULL && atomic_load(&fsnotify_host_poll_ms) == 0)
        return HOST_NOT_STARTED;
    lock(&host_lock);
    if (!host_worker_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, host_worker_main, NULL) == 0) {
            pthread_detach(thread);
            host_worker_started = true;
        }
    }
    t->handle = handle;
    t->polled = handle == NULL;
    if (t->polled) {
        t->next_poll_ms = now_ms() + atomic_load(&fsnotify_host_poll_ms);
        atomic_fetch_add(&fsnotify_stats.host_polled, 1);
        notify(&host_cond);
    } else {
        atomic_fetch_add(&fsnotify_stats.host_watched, 1);
    }
    host_target_retain(t);
    list_add_tail(&host_targets, &t->link);
    unlock(&host_lock);
    if (t->polled) {
        // A polled target needs no descriptor between comparisons.
        lock(&t->lock);
        close(t->host_fd);
        t->host_fd = -1;
        unlock(&t->lock);
    }
    return t->polled ? HOST_POLLED : HOST_WATCHED;
}

// Stops backend reports and timer comparisons. Called by the owner before it
// drops its reference; a report or comparison in progress holds its own.
static void host_target_stop(struct fsnotify_host_target *t) {
    lock(&t->lock);
    void *handle = t->stopped ? NULL : t->handle;
    bool was_stopped = t->stopped;
    t->stopped = true;
    t->handle = NULL;
    unlock(&t->lock);
    if (handle != NULL)
        t->backend->unwatch(handle);
    if (was_stopped)
        return;
    lock(&host_lock);
    bool listed = !list_null(&t->link) && !list_empty(&t->link);
    if (listed) {
        list_remove(&t->link);
        list_init(&t->link);
        atomic_fetch_sub(t->polled ? &fsnotify_stats.host_polled : &fsnotify_stats.host_watched, 1);
    }
    unlock(&host_lock);
    if (listed)
        host_target_release(t);
}

void fsnotify_host_event(struct fsnotify_host_target *t, const char *UNUSED(name)) {
    atomic_fetch_add(&fsnotify_stats.host_reports, 1);
    lock(&host_lock);
    if (!list_null(&t->link) && !list_empty(&t->link)) {
        uint64_t now = now_ms();
        if (!t->dirty) {
            t->dirty = true;
            t->first_dirty_ms = now;
            notify(&host_cond);
        }
        t->last_dirty_ms = now;
    }
    unlock(&host_lock);
}

void fsnotify_host_overflow(struct fsnotify_host_target *t) {
    fsnotify_host_event(t, NULL);
    overflow_watchers(t->mount, t->ino);
}

void fsnotify_host_set_suspended(bool suspended) {
    lock(&host_lock);
    bool resumed = host_suspended && !suspended;
    host_suspended = suspended;
    if (resumed) {
        // Changes made while suspended were not reported: compare everything.
        uint64_t now = now_ms();
        struct fsnotify_host_target *t;
        list_for_each_entry(&host_targets, t, link) {
            if (!t->dirty)
                t->first_dirty_ms = now;
            t->dirty = true;
            t->last_dirty_ms = now;
        }
        atomic_fetch_add(&fsnotify_stats.resyncs, 1);
    }
    notify(&host_cond);
    unlock(&host_lock);
}

bool fsnotify_host_suspended(void) {
    lock(&host_lock);
    bool s = host_suspended;
    unlock(&host_lock);
    return s;
}

// Records a change made by the guest so that a later backend report for the
// same change does not produce a second event.
static void host_refresh(struct fsnotify_host_target *t, const char *name) {
    lock(&t->lock);
    int fd = t->host_fd;
    bool own = false;
    if (fd < 0 && t->host_path != NULL) {
        fd = host_open(t->host_path, t->isdir);
        own = true;
    }
    if (fd < 0) {
        unlock(&t->lock);
        return;
    }
    struct stat st;
    if (name[0] == '\0' || !t->isdir) {
        if (fstat(fd, &st) == 0)
            snap_fill(&t->self, &st);
    } else {
        bool exists = fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
        struct snap_entry *e = snap_find(t, name);
        if (e != NULL && exists) {
            snap_fill(e, &st);
        } else if (e != NULL) {
            size_t i = e - t->entries;
            free(e->name);
            memmove(&t->entries[i], &t->entries[i + 1], (t->nentries - i - 1) * sizeof(*e));
            t->nentries--;
        } else if (exists) {
            struct snap_entry *ne = realloc(t->entries, (t->nentries + 1) * sizeof(*ne));
            if (ne != NULL)
                t->entries = ne;
            char *copy = ne != NULL ? strdup(name) : NULL;
            if (copy != NULL) {
                // Into its sorted place: a sort per new name made creating n
                // files in a watched folder cost O(n^2 log n).
                size_t lo = 0, hi = t->nentries;
                while (lo < hi) {
                    size_t mid = lo + (hi - lo) / 2;
                    if (strcmp(ne[mid].name, copy) < 0)
                        lo = mid + 1;
                    else
                        hi = mid;
                }
                memmove(&ne[lo + 1], &ne[lo], (t->nentries - lo) * sizeof(*ne));
                ne[lo].name = copy;
                snap_fill(&ne[lo], &st);
                t->nentries++;
            }
        }
    }
    if (own)
        close(fd);
    unlock(&t->lock);
}

static bool snap_same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

// Events found by a comparison, delivered after the target lock is dropped.
struct host_report {
    struct host_report *next;
    uint32_t mask, cookie;
    bool self;
    char name[];
};

static void report_add(struct host_report ***tail, const char *name, uint32_t mask, uint32_t cookie) {
    size_t len = name ? strlen(name) : 0;
    struct host_report *r = malloc(sizeof(*r) + len + 1);
    if (r == NULL)
        return;
    r->next = NULL;
    r->mask = mask;
    r->cookie = cookie;
    r->self = name == NULL;
    memcpy(r->name, name ? name : "", len + 1);
    **tail = r;
    *tail = &r->next;
}

// Compares the directory with its snapshot and reports the differences.
static void host_compare_dir(struct fsnotify_host_target *t, struct snap_entry *now, size_t n_now,
        struct host_report ***tail) {
    bool *gone = calloc(t->nentries + 1, sizeof(bool));
    bool *added = calloc(n_now + 1, sizeof(bool));
    if (gone == NULL || added == NULL) {
        free(gone);
        free(added);
        return;
    }
    size_t i = 0, j = 0;
    while (i < t->nentries || j < n_now) {
        int c = i == t->nentries ? 1 : j == n_now ? -1 : strcmp(t->entries[i].name, now[j].name);
        if (c < 0) {
            gone[i++] = true;
        } else if (c > 0) {
            added[j++] = true;
        } else {
            struct snap_entry *o = &t->entries[i], *x = &now[j];
            uint32_t isdir = S_ISDIR(x->mode) ? IN_ISDIR_ : 0;
            if (o->ino != x->ino || (o->mode & S_IFMT) != (x->mode & S_IFMT)) {
                gone[i] = true;
                added[j] = true;
            } else if (!S_ISDIR(x->mode) && (o->size != x->size || !snap_same_time(o->mtime, x->mtime))) {
                report_add(tail, x->name, IN_MODIFY_ | isdir, 0);
            } else if (!S_ISDIR(x->mode) && x->nlink == 0 && o->nlink != 0) {
                // On its way out: the end of that changes the directory,
                // and the comparison after it tells of the deletion.
            } else if (o->mode != x->mode || (!S_ISDIR(x->mode) && o->nlink != x->nlink) ||
                    (!S_ISDIR(x->mode) && !snap_same_time(o->ctime, x->ctime))) {
                report_add(tail, x->name, IN_ATTRIB_ | isdir, 0);
            }
            i++;
            j++;
        }
    }
    // An entry that left under one name and appeared under another with the
    // same host inode was renamed.
    for (i = 0; i < t->nentries; i++) {
        if (!gone[i])
            continue;
        for (j = 0; j < n_now; j++) {
            if (added[j] && now[j].ino == t->entries[i].ino &&
                    (now[j].mode & S_IFMT) == (t->entries[i].mode & S_IFMT)) {
                uint32_t isdir = S_ISDIR(now[j].mode) ? IN_ISDIR_ : 0;
                uint32_t cookie = fsnotify_next_cookie();
                report_add(tail, t->entries[i].name, IN_MOVED_FROM_ | isdir, cookie);
                report_add(tail, now[j].name, IN_MOVED_TO_ | isdir, cookie);
                gone[i] = added[j] = false;
                break;
            }
        }
    }
    for (i = 0; i < t->nentries; i++)
        if (gone[i])
            report_add(tail, t->entries[i].name,
                    IN_DELETE_ | (S_ISDIR(t->entries[i].mode) ? IN_ISDIR_ : 0), 0);
    for (j = 0; j < n_now; j++)
        if (added[j])
            report_add(tail, now[j].name, IN_CREATE_ | (S_ISDIR(now[j].mode) ? IN_ISDIR_ : 0), 0);
    free(gone);
    free(added);
}

// One comparison of a target with the host (worker thread).
static void host_compare(struct fsnotify_host_target *t) {
    struct host_report *reports = NULL, **tail = &reports;
    bool dead = false;
    lock(&t->lock);
    if (t->stopped) {
        unlock(&t->lock);
        return;
    }
    atomic_fetch_add(&fsnotify_stats.host_comparisons, 1);
    int fd = t->host_fd;
    bool own = false;
    if (fd < 0) {
        fd = host_open(t->host_path, t->isdir);
        own = fd >= 0;
    }
    struct stat st;
    bool self_ok = fd >= 0 && fstat(fd, &st) == 0 && st.st_nlink > 0;
    // A polled target is found by path: a different object there now means
    // the watched one is gone.
    if (self_ok && own && st.st_ino != t->self.ino)
        self_ok = false;
    if (!self_ok) {
        // Gone: so is everything it held (Linux reports each removal).
        dead = true;
        for (size_t i = 0; i < t->nentries; i++)
            report_add(&tail, t->entries[i].name,
                    IN_DELETE_ | (S_ISDIR(t->entries[i].mode) ? IN_ISDIR_ : 0), 0);
        snap_free(t->entries, t->nentries);
        t->entries = NULL;
        t->nentries = 0;
    } else {
        struct snap_entry self;
        snap_fill(&self, &st);
        if (!t->isdir && (self.size != t->self.size || !snap_same_time(self.mtime, t->self.mtime)))
            report_add(&tail, NULL, IN_MODIFY_, 0);
        else if (self.mode != t->self.mode || (!t->isdir && self.nlink != t->self.nlink))
            report_add(&tail, NULL, IN_ATTRIB_ | (t->isdir ? IN_ISDIR_ : 0), 0);
        t->self = self;
        struct snap_entry *now = NULL;
        size_t n_now = 0;
        if (t->isdir && snap_scan(fd, &now, &n_now)) {
            host_compare_dir(t, now, n_now, &tail);
            snap_free(t->entries, t->nentries);
            t->entries = now;
            t->nentries = n_now;
        }
    }
    if (own)
        close(fd);
    unlock(&t->lock);

    if (reports != NULL || dead)
        namespace_changed();
    while (reports != NULL) {
        struct host_report *r = reports;
        reports = r->next;
        atomic_fetch_add(&fsnotify_stats.host_events, 1);
        if (r->self)
            deliver_common(t->mount, false, 0, NULL, true, t->ino, r->mask, r->cookie, false);
        else
            deliver_common(t->mount, true, t->ino, r->name, false, 0, r->mask, r->cookie, false);
        free(r);
    }
    if (dead)
        inode_dead(t->mount, t->ino);
}

#define HOST_SLACK_MS 25

// The worker: compares dirty targets once they settle, and polled targets on
// their timer. It sleeps without a timeout while nothing is pending, so an
// idle set of watches costs no wake-ups.
static void *host_worker_main(void *UNUSED(arg)) {
    lock(&host_lock);
    for (;;) {
        uint64_t now = now_ms();
        uint64_t settle = atomic_load(&fsnotify_host_settle_ms);
        uint64_t max_delay = atomic_load(&fsnotify_host_max_delay_ms);
        uint64_t poll = atomic_load(&fsnotify_host_poll_ms);
        uint64_t next = UINT64_MAX;
        struct fsnotify_host_target *due = NULL, *t;
        if (!host_suspended) {
            list_for_each_entry(&host_targets, t, link) {
                uint64_t at = UINT64_MAX;
                if (t->dirty) {
                    uint64_t quiet = t->last_dirty_ms + settle;
                    uint64_t latest = t->first_dirty_ms + max_delay;
                    at = quiet < latest ? quiet : latest;
                }
                if (t->polled && t->next_poll_ms < at)
                    at = t->next_poll_ms;
                // Targets due within the slack are taken in the same wake-up.
                if (at <= now + HOST_SLACK_MS) {
                    due = t;
                    break;
                }
                if (at < next)
                    next = at;
            }
        }
        if (due != NULL) {
            due->dirty = false;
            if (due->polled)
                due->next_poll_ms = now + poll;
            host_target_retain(due);
            unlock(&host_lock);
            host_compare(due);
            host_target_release(due);
            lock(&host_lock);
            continue;
        }
        struct timespec wait = {0};
        if (next != UINT64_MAX) {
            uint64_t ms = next - now;
            wait.tv_sec = ms / 1000;
            wait.tv_nsec = (ms % 1000) * 1000000;
        }
        int err = wait_for_ignore_signals(&host_cond, &host_lock, next == UINT64_MAX ? NULL : &wait);
        (void) err;
        atomic_fetch_add(&fsnotify_stats.host_wakeups, 1);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Linux host backend: one host inotify instance and a reader thread that
// passes every report to the core, which coalesces them.

#if defined(__linux__)
#include <poll.h>
#include <sys/inotify.h>

struct linux_watch {
    struct list link;
    int host_wd;
    struct fsnotify_host_target *target;
};

static lock_t linux_lock = LOCK_INITIALIZER;
static int linux_ifd = -1;
static struct list linux_watches = {&linux_watches, &linux_watches};

static void *linux_thread_main(void *UNUSED(arg)) {
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t len = read(linux_ifd, buf, sizeof(buf));
        if (len < 0 && errno == EINTR)
            continue;
        if (len <= 0)
            return NULL;
        for (char *p = buf; p < buf + len;) {
            struct inotify_event *ev = (struct inotify_event *) p;
            p += sizeof(*ev) + ev->len;
            // Retain under the lock; report outside it.
            struct fsnotify_host_target *targets[16];
            int n = 0;
            lock(&linux_lock);
            struct linux_watch *w;
            list_for_each_entry(&linux_watches, w, link) {
                if ((w->host_wd == ev->wd || (ev->mask & IN_Q_OVERFLOW)) && n < 16) {
                    fsnotify_host_target_retain(w->target);
                    targets[n++] = w->target;
                }
            }
            unlock(&linux_lock);
            for (int i = 0; i < n; i++) {
                if (ev->mask & IN_Q_OVERFLOW)
                    fsnotify_host_overflow(targets[i]);
                else
                    fsnotify_host_event(targets[i], ev->len ? ev->name : NULL);
                fsnotify_host_target_release(targets[i]);
            }
        }
    }
}

static void *linux_watch(int host_fd, bool UNUSED(is_dir), struct fsnotify_host_target *target) {
    lock(&linux_lock);
    if (linux_ifd < 0) {
        linux_ifd = inotify_init1(IN_CLOEXEC);
        pthread_t thread;
        if (linux_ifd < 0 || pthread_create(&thread, NULL, linux_thread_main, NULL) != 0) {
            if (linux_ifd >= 0)
                close(linux_ifd);
            linux_ifd = -1;
            unlock(&linux_lock);
            return NULL;
        }
        pthread_detach(thread);
    }
    char proc_path[64];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", host_fd);
    int wd = inotify_add_watch(linux_ifd, proc_path,
            IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO |
            IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF);
    struct linux_watch *w = NULL;
    if (wd >= 0 && (w = calloc(1, sizeof(*w))) != NULL) {
        w->host_wd = wd;
        w->target = target;
        fsnotify_host_target_retain(target);
        list_add_tail(&linux_watches, &w->link);
    }
    unlock(&linux_lock);
    return w;
}

static void linux_unwatch(void *handle) {
    struct linux_watch *w = handle;
    lock(&linux_lock);
    list_remove(&w->link);
    bool shared = false;
    struct linux_watch *o;
    list_for_each_entry(&linux_watches, o, link) {
        if (o->host_wd == w->host_wd)
            shared = true;
    }
    if (!shared)
        inotify_rm_watch(linux_ifd, w->host_wd);
    unlock(&linux_lock);
    fsnotify_host_target_release(w->target);
    free(w);
}

const struct fsnotify_host_backend fsnotify_linux_backend = {
    .name = "linux-inotify",
    .watch = linux_watch,
    .unwatch = linux_unwatch,
};
#endif
