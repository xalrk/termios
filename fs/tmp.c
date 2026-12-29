// tmpfs: a file system kept in memory, created by mount -t tmpfs.
//
// Layout. A directory inode keeps its entries (struct tmp_dirent) on a list;
// an entry names an inode, and an inode lists the entries that name it, so
// hard links, rename and getpath need no path strings. Directory listings
// begin with "." and "..", then the entries in creation order.
//
// Lifetime. Inodes and entries are reference counted, and every count is
// changed with the file system's lock (tmp_fs.lock) held. An inode is held
// by each entry naming it, by each entry inside it (a directory), by each
// descriptor open on it and, for the root, by the mount. An entry is held
// while it is in the namespace and by each directory descriptor whose read
// position is on it, so an entry that is unlinked or renamed away stays on
// its directory's list, marked removed, until no position refers to it. An
// unlinked file stays usable until its last descriptor (or mapping, which
// holds a descriptor) goes.
//
// Locking. tmp_fs.lock serializes every namespace change and lookup, so
// rename across directories and the checks before it are atomic. Each inode's
// lock covers its data and its stat fields; take it after the file system
// lock, never before. Reads and writes take only the inode lock.
//
// File data is a sparse set of 4 KiB heap pages in a small radix tree: a
// page exists once something is written to it, and growing a file allocates
// nothing. Every page is charged to the mount's size (ENOSPC past it) and to
// the guest memory cap that anonymous memory uses (ENOMEM past it), and the
// charge goes when the page does: on truncate, and when the last name and the
// last descriptor of the file are gone (also at umount). A file is moved to a
// host shared-memory file the first time it is mapped, so that MAP_SHARED
// mappings and read/write see the same bytes; from then on every page up to
// its size is charged, since stores through a mapping are not seen, and it
// keeps its host descriptor until it is freed. FIFOs are host FIFOs, created on first open in a private host
// directory, so that blocking opens, end of file and poll behave as Linux.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/errno.h"
#include "kernel/mm.h"
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/real.h"
#include "platform/platform.h"
#include "util/timer.h"
#include "debug.h"

#define TMPFS_MAGIC 0x01021994
#define TMPFS_BLOCK 4096
// Linux tmpfs reports a directory's size as 20 bytes per entry.
#define BOGO_DIRENT_SIZE 20
#define UTIME_NOW_ ((1l << 30) - 1l)
#define UTIME_OMIT_ ((1l << 30) - 2l)

// fcntl(2) F_ADD_SEALS

struct tmp_fs {
    lock_t lock;
    struct tmp_inode *root;
    dev_t_ dev;
    // Limits as Linux's defaults, half of memory and half as many inodes as
    // memory has pages, where memory is RAM or the guest memory cap,
    // whichever is smaller.
    uint64_t size_limit;
    uint64_t inode_limit;
    _Atomic uint64_t blocks_used; // TMPFS_BLOCK units charged: data, index nodes, metadata
    uint64_t inodes;
    uint64_t names;      // entries in the namespace; counted against inode_limit too (fs->lock)
    uint64_t meta_bytes; // inodes, entries, link targets (fs->lock)
    uint64_t meta_pages; // pages charged for meta_bytes (fs->lock)
    lock_t debt_lock;
    uint64_t policy_debt; // memory admission debt of the charged pages (debt_lock)
    char *fifo_dir; // host directory for FIFOs, made on first use
};

struct tmp_inode {
    unsigned refcount; // fs->lock
    lock_t lock;
    struct tmp_fs *fs;
    struct statbuf stat; // lock; nlink also changes with fs->lock held
    struct list links; // entries naming this inode (fs->lock)

    // directories (fs->lock)
    struct list children;
    unsigned long next_index;

    // regular files (lock)
    void *pages;          // radix tree of data pages, pages_height levels
    unsigned pages_height;
    uint64_t charged;     // data pages charged to the mount and the memory cap
    uint64_t nodes;       // index nodes of pages, charged the same way
    int host_fd; // -1 until the file is first mapped
    uint64_t host_length; // of the host file, which never shrinks (see file_resize_locked)
    // memfd files: a mapped file is charged by the page when a page is first
    // written (by write(2) or through a mapping, P_FILE_TOUCH), not for its
    // whole host file, so large sparse mappings stay free. touched marks
    // the host file's charged pages; the marks stay until the data is
    // freed, also when the file shrinks (lock).
    bool touch_charge;
    uint8_t *touched;
    unsigned seals;       // F_SEAL_*, kept from the first F_ADD_SEALS on (lock)
    uint64_t touched_bytes; // of the bitmap, whose pages count in nodes

    // symbolic links
    char *target;

    struct tmp_xattr *xattrs; // extended attributes (fs->lock)

    // FIFOs: the host FIFO exists once fifo_made is set (fs->lock)
    bool fifo_made;

    // flock (lock)
    unsigned flock_shared;
    bool flock_exclusive;
    cond_t flock_cond;

    // path of the last name, kept when the last name goes while the inode
    // is still open, for getpath (fs->lock)
    char *deleted_path;
    bool nameless; // made with O_TMPFILE: may get its first name (fs->lock)
};

// An extended attribute, charged like the rest of the metadata: the names and
// values of a mount count against its size and the guest memory cap.
struct tmp_xattr {
    struct tmp_xattr *next;
    size_t name_len; // with the zero byte
    size_t size;     // of the value
    char data[];     // the name, then the value
};

struct tmp_dirent {
    char name[MAX_NAME + 1];
    struct tmp_inode *dir;   // the directory holding this entry
    struct tmp_inode *inode; // what it names
    unsigned long index;     // position in the directory's listing
    bool removed;
    unsigned refcount; // fs->lock
    struct list dir_link;   // in dir->children
    struct list inode_link; // in inode->links
};

#define FLOCK_NONE 0
#define FLOCK_SHARED 1
#define FLOCK_EXCLUSIVE 2

extern const struct fd_ops tmpfs_fdops;

static struct tmp_fs *tmp_fs_of(struct mount *mount) {
    return mount->data;
}

static void stat_set_now(dword_t *sec, dword_t *nsec) {
    struct timespec now = timespec_now(CLOCK_REALTIME);
    *sec = (dword_t) now.tv_sec;
    *nsec = (dword_t) now.tv_nsec;
}

#define TOUCH_A 1
#define TOUCH_M 2
#define TOUCH_C 4
// Caller holds inode->lock.
static void inode_touch_locked(struct tmp_inode *inode, int which) {
    if (which & TOUCH_A) stat_set_now(&inode->stat.atime, &inode->stat.atime_nsec);
    if (which & TOUCH_M) stat_set_now(&inode->stat.mtime, &inode->stat.mtime_nsec);
    if (which & TOUCH_C) stat_set_now(&inode->stat.ctime, &inode->stat.ctime_nsec);
}

// What was read moves the access time as relatime has it: only when that was
// not after the last change, or a day ago. Caller holds inode->lock.
static void inode_accessed_locked(struct tmp_inode *inode, struct mount *mount, int flags) {
    if ((flags & O_NOATIME_) || (mount->flags & MS_NOATIME_) ||
            ((mount->flags & MS_NODIRATIME_) && S_ISDIR(inode->stat.mode)))
        return;
    struct statbuf *stat = &inode->stat;
    bool after_m = stat->atime != stat->mtime ? stat->atime > stat->mtime : stat->atime_nsec > stat->mtime_nsec;
    bool after_c = stat->atime != stat->ctime ? stat->atime > stat->ctime : stat->atime_nsec > stat->ctime_nsec;
    if (after_m && after_c && (dword_t) time(NULL) - stat->atime < 24 * 60 * 60)
        return;
    inode_touch_locked(inode, TOUCH_A);
}

static void inode_touch(struct tmp_inode *inode, int which) {
    lock(&inode->lock);
    inode_touch_locked(inode, which);
    unlock(&inode->lock);
}

static void inode_add_nlink(struct tmp_inode *inode, int delta) {
    lock(&inode->lock);
    inode->stat.nlink += delta;
    inode_touch_locked(inode, TOUCH_C);
    unlock(&inode->lock);
}

static uint64_t size_blocks(uint64_t size) {
    return (size + TMPFS_BLOCK - 1) / TMPFS_BLOCK;
}

// ======== CHARGES ========

static int pages_charge(struct tmp_fs *fs, uint64_t pages);
static void pages_uncharge(struct tmp_fs *fs, uint64_t pages);

// Metadata (inodes, entries, link targets, deleted names) is host memory
// too: its bytes are charged in whole pages like file data. Caller holds
// fs->lock.
static int meta_charge(struct tmp_fs *fs, size_t bytes) {
    uint64_t pages = size_blocks(fs->meta_bytes + bytes);
    if (pages > fs->meta_pages) {
        int err = pages_charge(fs, pages - fs->meta_pages);
        if (err < 0)
            return err;
        fs->meta_pages = pages;
    }
    fs->meta_bytes += bytes;
    return 0;
}

static void meta_uncharge(struct tmp_fs *fs, size_t bytes) {
    fs->meta_bytes -= bytes;
    uint64_t pages = size_blocks(fs->meta_bytes);
    if (pages < fs->meta_pages) {
        pages_uncharge(fs, fs->meta_pages - pages);
        fs->meta_pages = pages;
    }
}

// ======== INODES ========

// Caller holds fs->lock.
static struct tmp_inode *inode_new(struct tmp_fs *fs, mode_t_ mode) {
    if (fs->inodes >= fs->inode_limit)
        return ERR_PTR(_ENOSPC);
    int err = meta_charge(fs, sizeof(struct tmp_inode));
    if (err < 0)
        return ERR_PTR(err);
    struct tmp_inode *inode = calloc(1, sizeof(struct tmp_inode));
    if (inode == NULL) {
        meta_uncharge(fs, sizeof(struct tmp_inode));
        return ERR_PTR(_ENOMEM);
    }
    inode->refcount = 0;
    lock_init(&inode->lock);
    cond_init(&inode->flock_cond);
    inode->fs = fs;
    list_init(&inode->links);
    list_init(&inode->children);
    inode->host_fd = -1;
    inode->seals = F_SEAL_SEAL_; // only a memfd made for it takes others
    static _Atomic ino_t next_inode = 1;
    inode->stat.inode = next_inode++;
    inode->stat.dev = fs->dev;
    inode->stat.mode = mode;
    inode->stat.nlink = S_ISDIR(mode) ? 2 : 1;
    inode->stat.uid = current ? current->fsuid : 0;
    inode->stat.gid = current ? current->fsgid : 0;
    inode->stat.blksize = TMPFS_BLOCK;
    if (S_ISDIR(mode))
        inode->stat.size = 2 * BOGO_DIRENT_SIZE;
    inode_touch_locked(inode, TOUCH_A | TOUCH_M | TOUCH_C);
    inode->stat.has_btime = true;
    inode->stat.btime = inode->stat.ctime;
    inode->stat.btime_nsec = inode->stat.ctime_nsec;
    fs->inodes++;
    return inode;
}

static void file_free_data(struct tmp_inode *inode);

static size_t xattr_bytes(const struct tmp_xattr *xattr) {
    return sizeof(struct tmp_xattr) + xattr->name_len + xattr->size;
}

static void inode_free(struct tmp_inode *inode) {
    struct tmp_fs *fs = inode->fs;
    if (S_ISREG(inode->stat.mode)) {
        file_free_data(inode);
        if (inode->host_fd >= 0)
            close(inode->host_fd);
    }
    size_t meta = sizeof(struct tmp_inode);
    if (S_ISLNK(inode->stat.mode) && inode->target != NULL) {
        meta += strlen(inode->target) + 1;
        free(inode->target);
    }
    if (S_ISFIFO(inode->stat.mode) && inode->fifo_made && fs->fifo_dir != NULL) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%llu", fs->fifo_dir, (unsigned long long) inode->stat.inode);
        unlink(path);
    }
    if (inode->deleted_path != NULL)
        meta += strlen(inode->deleted_path) + 1;
    free(inode->deleted_path);
    while (inode->xattrs != NULL) {
        struct tmp_xattr *xattr = inode->xattrs;
        inode->xattrs = xattr->next;
        meta += xattr_bytes(xattr);
        free(xattr);
    }
    cond_destroy(&inode->flock_cond);
    fs->inodes--;
    free(inode);
    meta_uncharge(fs, meta);
}

// Caller holds fs->lock.
static struct tmp_inode *tmp_inode_get(struct tmp_inode *inode) {
    inode->refcount++;
    return inode;
}

// Caller holds fs->lock.
static void tmp_inode_put(struct tmp_inode *inode) {
    assert(inode->refcount > 0);
    if (--inode->refcount == 0)
        inode_free(inode);
}

// ======== DIRECTORY ENTRIES ========

static void dirent_put(struct tmp_dirent *dirent) {
    assert(dirent->refcount > 0);
    if (--dirent->refcount > 0)
        return;
    assert(dirent->removed);
    list_remove(&dirent->dir_link);
    list_remove(&dirent->inode_link);
    struct tmp_inode *inode = dirent->inode, *dir = dirent->dir;
    free(dirent);
    meta_uncharge(dir->fs, sizeof(struct tmp_dirent));
    tmp_inode_put(inode);
    tmp_inode_put(dir);
}

static struct tmp_dirent *dir_find(struct tmp_inode *dir, const char *name) {
    struct tmp_dirent *d;
    list_for_each_entry(&dir->children, d, dir_link) {
        if (!d->removed && strcmp(d->name, name) == 0)
            return d;
    }
    return NULL;
}

static bool dir_is_empty(struct tmp_inode *dir) {
    struct tmp_dirent *d;
    list_for_each_entry(&dir->children, d, dir_link) {
        if (!d->removed)
            return false;
    }
    return true;
}

// The live entry naming inode, or NULL (the root, or an unlinked inode).
static struct tmp_dirent *inode_name(struct tmp_inode *inode) {
    struct tmp_dirent *d;
    list_for_each_entry(&inode->links, d, inode_link) {
        if (!d->removed)
            return d;
    }
    return NULL;
}

static void dir_size_add(struct tmp_inode *dir, int entries) {
    lock(&dir->lock);
    dir->stat.size += (qword_t) (entries * BOGO_DIRENT_SIZE);
    inode_touch_locked(dir, TOUCH_M | TOUCH_C);
    unlock(&dir->lock);
}

// Caller holds fs->lock.
static struct tmp_dirent *dirent_new(struct tmp_fs *fs, const char *name) {
    if (strlen(name) > MAX_NAME - 1)
        return ERR_PTR(_ENAMETOOLONG);
    int err = meta_charge(fs, sizeof(struct tmp_dirent));
    if (err < 0)
        return ERR_PTR(err);
    struct tmp_dirent *d = calloc(1, sizeof(struct tmp_dirent));
    if (d == NULL) {
        meta_uncharge(fs, sizeof(struct tmp_dirent));
        return ERR_PTR(_ENOMEM);
    }
    strcpy(d->name, name);
    return d;
}

// Puts a new entry for inode into dir. Caller holds fs->lock and has checked
// the name is free.
static void dir_insert(struct tmp_inode *dir, struct tmp_dirent *d, struct tmp_inode *inode) {
    d->dir = tmp_inode_get(dir);
    d->inode = tmp_inode_get(inode);
    d->index = dir->next_index++;
    d->refcount = 1; // the namespace's
    list_add_tail(&dir->children, &d->dir_link);
    list_add_tail(&inode->links, &d->inode_link);
    dir->fs->names++;
    dir_size_add(dir, 1);
}

// A new name. Each name counts against nr_inodes, hard links too, as on
// Linux.
static int dir_link(struct tmp_inode *dir, const char *name, struct tmp_inode *inode) {
    if (dir->fs->names >= dir->fs->inode_limit)
        return _ENOSPC;
    struct tmp_dirent *d = dirent_new(dir->fs, name);
    if (IS_ERR(d))
        return PTR_ERR(d);
    dir_insert(dir, d, inode);
    return 0;
}

static int build_path(struct tmp_fs *fs, struct tmp_inode *inode, char *buf, size_t size);

// Takes an entry out of the namespace. Caller holds fs->lock.
static void dir_unlink(struct tmp_dirent *d) {
    struct tmp_inode *inode = d->inode;
    bool is_dir = S_ISDIR(inode->stat.mode);
    // The last name of an inode still in use (open, or the directory of a
    // kept entry): remember where it was, for getpath and /proc/PID/fd.
    if ((is_dir || inode->stat.nlink <= 1) && inode->refcount > 1 && inode->deleted_path == NULL) {
        char path[MAX_PATH];
        if (build_path(inode->fs, inode, path, sizeof(path)) == 0) {
            size_t n = strlen(path);
            if (n + sizeof(" (deleted)") <= sizeof(path) &&
                    meta_charge(inode->fs, n + sizeof(" (deleted)")) == 0) {
                strcpy(path + n, " (deleted)");
                inode->deleted_path = strdup(path);
                if (inode->deleted_path == NULL)
                    meta_uncharge(inode->fs, n + sizeof(" (deleted)"));
            }
        }
    }
    d->removed = true;
    d->dir->fs->names--;
    dir_size_add(d->dir, -1);
    if (is_dir) {
        inode_add_nlink(d->dir, -1);
        lock(&inode->lock);
        inode->stat.nlink = 0;
        inode_touch_locked(inode, TOUCH_C);
        unlock(&inode->lock);
    } else {
        inode_add_nlink(inode, -1);
    }
    dirent_put(d);
}

// ======== LOOKUP ========

static bool inode_may(struct tmp_inode *inode, int check) {
    lock(&inode->lock);
    struct statbuf stat = inode->stat;
    unlock(&inode->lock);
    return access_check(&stat, check) == 0;
}

// Walks a normalized path ("" is the root). Caller holds fs->lock.
static struct tmp_inode *walk(struct tmp_fs *fs, const char *path) {
    struct tmp_inode *inode = fs->root;
    char component[MAX_NAME + 1];
    int err = 0;
    while (path_next_component(&path, component, &err)) {
        if (!S_ISDIR(inode->stat.mode))
            return ERR_PTR(_ENOTDIR);
        struct tmp_dirent *d = dir_find(inode, component);
        if (d == NULL)
            return ERR_PTR(_ENOENT);
        inode = d->inode;
    }
    if (err < 0)
        return ERR_PTR(err);
    return inode;
}

// The directory holding the last component of path and that component.
// Caller holds fs->lock. The root itself has no parent: EBUSY.
static struct tmp_inode *walk_parent(struct tmp_fs *fs, const char *path, char *name) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return ERR_PTR(_EBUSY);
    size_t len = strlen(slash + 1);
    if (len > MAX_NAME - 1)
        return ERR_PTR(_ENAMETOOLONG);
    memcpy(name, slash + 1, len + 1);
    char parent[MAX_PATH];
    size_t plen = slash - path;
    memcpy(parent, path, plen);
    parent[plen] = '\0';
    struct tmp_inode *dir = walk(fs, parent);
    if (IS_ERR(dir))
        return dir;
    if (!S_ISDIR(dir->stat.mode))
        return ERR_PTR(_ENOTDIR);
    return dir;
}

// Path of inode inside the file system ("" for the root). Caller holds
// fs->lock.
static int build_path(struct tmp_fs *fs, struct tmp_inode *inode, char *buf, size_t size) {
    char *p = buf + size - 1;
    *p = '\0';
    while (inode != fs->root) {
        struct tmp_dirent *d = inode_name(inode);
        if (d == NULL)
            return _ENOENT;
        size_t n = strlen(d->name);
        if ((size_t) (p - buf) < n + 1)
            return _ENAMETOOLONG;
        p -= n;
        memcpy(p, d->name, n);
        *--p = '/';
        inode = d->dir;
    }
    memmove(buf, p, strlen(p) + 1);
    return 0;
}

// Linux's sticky directory rule: in a directory with S_ISVTX only the owner
// of the entry or of the directory (or root) may remove or rename it.
static int sticky_check(struct tmp_inode *dir, struct tmp_inode *inode) {
    if (!(dir->stat.mode & S_ISVTX) || fs_superuser())
        return 0;
    if (current->fsuid == inode->stat.uid || current->fsuid == dir->stat.uid)
        return 0;
    return _EPERM;
}

// ======== REGULAR FILE DATA ========

#define PAGE_TREE_SHIFT 9
#define PAGE_TREE_FANOUT (1u << PAGE_TREE_SHIFT)

struct page_node {
    void *slot[PAGE_TREE_FANOUT];
};

// Pages a tree of this height can index.
static uint64_t page_tree_span(unsigned height) {
    return height == 0 ? 0 : 1ull << (PAGE_TREE_SHIFT * height);
}

// Charges pages to the mount's size, then to the budget of all tmpfs mounts
// together, the guest memory cap and the memory admission policy
// (shmem_pages_charge).
static int pages_charge(struct tmp_fs *fs, uint64_t pages) {
    if (pages == 0)
        return 0;
    uint64_t used = atomic_fetch_add(&fs->blocks_used, pages);
    if (used + pages > fs->size_limit / TMPFS_BLOCK) {
        atomic_fetch_sub(&fs->blocks_used, pages);
        return _ENOSPC;
    }
    uint64_t debt = 0;
    if (!shmem_pages_charge((long) pages, &debt)) {
        atomic_fetch_sub(&fs->blocks_used, pages);
        return _ENOMEM;
    }
    if (debt != 0) {
        lock(&fs->debt_lock);
        fs->policy_debt += debt;
        unlock(&fs->debt_lock);
    }
    return 0;
}

// Admission debt is rounded to host pages per charge; it goes back in
// proportion, and whole when the mount's last page does.
static void pages_uncharge(struct tmp_fs *fs, uint64_t pages) {
    if (pages == 0)
        return;
    lock(&fs->debt_lock);
    uint64_t used = atomic_load(&fs->blocks_used);
    uint64_t debt = 0;
    if (fs->policy_debt != 0)
        debt = pages >= used ? fs->policy_debt :
            (uint64_t) ((unsigned __int128) fs->policy_debt * pages / used);
    fs->policy_debt -= debt;
    atomic_fetch_sub(&fs->blocks_used, pages);
    unlock(&fs->debt_lock);
    shmem_pages_uncharge((long) pages, debt);
}

// The data page at index, or NULL for a hole.
static char *page_lookup(struct tmp_inode *inode, uint64_t index) {
    if (index >= page_tree_span(inode->pages_height))
        return NULL;
    void *node = inode->pages;
    for (unsigned level = inode->pages_height; level > 0 && node != NULL; level--) {
        unsigned shift = PAGE_TREE_SHIFT * (level - 1);
        node = ((struct page_node *) node)->slot[(index >> shift) & (PAGE_TREE_FANOUT - 1)];
    }
    return node;
}

// An index node, charged as a page: a sparse file's index is host memory
// too, about three nodes per far-off page.
static struct page_node *page_node_new(struct tmp_inode *inode, int *err) {
    *err = pages_charge(inode->fs, 1);
    if (*err < 0)
        return NULL;
    struct page_node *node = calloc(1, sizeof(*node));
    if (node == NULL) {
        pages_uncharge(inode->fs, 1);
        *err = _ENOMEM;
        return NULL;
    }
    inode->nodes++;
    return node;
}

// The slot for the data page at index, adding tree levels and nodes on the
// way. NULL with *err set when a node cannot be had.
static void **page_slot(struct tmp_inode *inode, uint64_t index, int *err) {
    while (index >= page_tree_span(inode->pages_height)) {
        struct page_node *top = page_node_new(inode, err);
        if (top == NULL)
            return NULL;
        top->slot[0] = inode->pages;
        inode->pages = top;
        inode->pages_height++;
    }
    void **slot = &inode->pages;
    for (unsigned level = inode->pages_height; level > 0; level--) {
        if (*slot == NULL) {
            *slot = page_node_new(inode, err);
            if (*slot == NULL)
                return NULL;
        }
        unsigned shift = PAGE_TREE_SHIFT * (level - 1);
        slot = &((struct page_node *) *slot)->slot[(index >> shift) & (PAGE_TREE_FANOUT - 1)];
    }
    return slot;
}

// Frees the data pages at index first and above below node (a subtree of
// the given level whose first index is base), and every node left with
// nothing to cover. Returns the number of data pages freed and adds the
// nodes freed to *nodes. The depth is at most the tree height (6 for the
// largest file).
static uint64_t page_tree_trim(void **slot, unsigned level, uint64_t base, uint64_t first, uint64_t *nodes) {
    if (*slot == NULL)
        return 0;
    if (level == 0) {
        if (base < first)
            return 0;
        free(*slot);
        *slot = NULL;
        return 1;
    }
    uint64_t span = 1ull << (PAGE_TREE_SHIFT * (level - 1));
    struct page_node *node = *slot;
    uint64_t freed = 0;
    for (unsigned i = 0; i < PAGE_TREE_FANOUT; i++) {
        uint64_t child = base + i * span;
        if (child + span <= first)
            continue;
        freed += page_tree_trim(&node->slot[i], level - 1, child, first, nodes);
    }
    if (base >= first) {
        free(node);
        *slot = NULL;
        (*nodes)++;
    }
    return freed;
}

// Frees the data pages from first to before end below node, and returns how
// many. Nodes stay: the file keeps its length.
static uint64_t page_tree_punch(void **slot, unsigned level, uint64_t base, uint64_t first, uint64_t end) {
    if (*slot == NULL)
        return 0;
    if (level == 0) {
        free(*slot);
        *slot = NULL;
        return 1;
    }
    uint64_t span = 1ull << (PAGE_TREE_SHIFT * (level - 1));
    uint64_t freed = 0;
    for (unsigned i = 0; i < PAGE_TREE_FANOUT; i++) {
        uint64_t child = base + i * span;
        if (child + span > first && child < end)
            freed += page_tree_punch(&((struct page_node *) *slot)->slot[i], level - 1, child, first, end);
    }
    return freed;
}

// The first index from from on with a data page, or without one, below node,
// which covers span indexes from base on; UINT64_MAX if there is none.
static uint64_t page_tree_next(void *node, unsigned level, uint64_t base, uint64_t from, bool data) {
    uint64_t start = from > base ? from : base;
    if (node == NULL)
        return data ? UINT64_MAX : start;
    if (level == 0)
        return data ? start : UINT64_MAX;
    uint64_t span = 1ull << (PAGE_TREE_SHIFT * (level - 1));
    for (unsigned i = 0; i < PAGE_TREE_FANOUT; i++) {
        uint64_t child = base + i * span;
        if (child + span <= from)
            continue;
        uint64_t found = page_tree_next(((struct page_node *) node)->slot[i], level - 1, child, from, data);
        if (found != UINT64_MAX)
            return found;
    }
    return UINT64_MAX;
}

// Frees every data page and the charge of the file. Caller holds the inode's
// lock or the last reference.
static void touched_free(struct tmp_inode *inode);

static void file_free_data(struct tmp_inode *inode) {
    touched_free(inode);
    uint64_t nodes = 0;
    page_tree_trim(&inode->pages, inode->pages_height, 0, 0, &nodes);
    inode->pages = NULL;
    inode->pages_height = 0;
    pages_uncharge(inode->fs, inode->charged + inode->nodes);
    inode->charged = 0;
    inode->nodes = 0;
}

// Makes bytes from..to of the host file read as zeros and gives their
// storage back where the host can: whole blocks are punched out, the rest is
// overwritten.
static int host_zero_range(int fd, uint64_t from, uint64_t to) {
    const uint64_t block = 65536;
    uint64_t first = (from + block - 1) / block * block, last = to / block * block;
    if (first < last) {
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE)
        if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t) first, (off_t) (last - first)) < 0)
            first = last = from;
#elif defined(F_PUNCHHOLE)
        fpunchhole_t hole = {.fp_offset = (off_t) first, .fp_length = (off_t) (last - first)};
        if (fcntl(fd, F_PUNCHHOLE, &hole) < 0)
            first = last = from;
#else
        first = last = from;
#endif
    } else {
        first = last = from;
    }
    static const char zeros[4096];
    for (int part = 0; part < 2; part++) {
        uint64_t at = part == 0 ? from : last, end = part == 0 ? first : to;
        while (at < end) {
            size_t n = end - at < sizeof(zeros) ? end - at : sizeof(zeros);
            ssize_t done = pwrite(fd, zeros, n, (off_t) at);
            if (done < 0)
                return errno_map();
            at += done;
        }
    }
    return 0;
}

static void file_set_size_locked(struct tmp_inode *inode, uint64_t size) {
    inode->stat.size = size;
    inode->stat.blocks = inode->charged * (TMPFS_BLOCK / 512);
}

// ======== SEALS (memfd) ========

int tmpfs_get_seals(struct fd *fd) {
    if (fd->ops != &tmpfs_fdops || !S_ISREG(fd->tmpfs.inode->stat.mode))
        return _EINVAL;
    lock(&fd->tmpfs.inode->lock);
    int seals = fd->tmpfs.inode->seals;
    unlock(&fd->tmpfs.inode->lock);
    return seals;
}

// Whether this process has the file mapped shared and writable: it could not
// be sealed against writing then.
static bool file_has_writable_map(struct fd *fd) {
    struct mem *mem = current->mem;
    bool found = false;
    read_wrlock(&mem->lock);
    for (page_t page = 0; page < MEM_PAGES && !found; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL || (pt_entry_flags(entry) & (P_SHARED | P_WRITE)) != (P_SHARED | P_WRITE))
            continue;
        struct fd *mapped = entry->data->fd;
        found = mapped != NULL && mapped->ops == &tmpfs_fdops && mapped->tmpfs.inode == fd->tmpfs.inode;
    }
    read_wrunlock(&mem->lock);
    return found;
}

int tmpfs_add_seals(struct fd *fd, dword_t seals) {
    if (fd->ops != &tmpfs_fdops || !S_ISREG(fd->tmpfs.inode->stat.mode))
        return _EINVAL;
    if (!(fd->flags & (O_WRONLY_ | O_RDWR_)))
        return _EPERM;
    if (seals & ~F_ALL_SEALS_)
        return _EINVAL;
    struct tmp_inode *inode = fd->tmpfs.inode;
    int err = 0;
    bool mapped = (seals & F_SEAL_WRITE_) && file_has_writable_map(fd); // mem->lock comes first
    lock(&inode->lock);
    if (inode->seals & F_SEAL_SEAL_)
        err = _EPERM;
    else if ((seals & F_SEAL_WRITE_) && !(inode->seals & F_SEAL_WRITE_) && mapped)
        err = _EBUSY;
    else
        inode->seals |= seals;
    unlock(&inode->lock);
    return err;
}

// ======== CHARGED BY THE PAGE (memfd) ========

// The bitmap's pages are charged with the index nodes (inode->nodes), and
// given back with them by file_free_data.
static void touched_free(struct tmp_inode *inode) {
    free(inode->touched);
    inode->touched = NULL;
    inode->touched_bytes = 0;
}

// Makes the bitmap at least bytes long, charging its new pages. Caller holds
// inode->lock (not fs->lock, which nests outside it).
static int touched_grow_locked(struct tmp_inode *inode, uint64_t bytes) {
    if (bytes <= inode->touched_bytes)
        return 0;
    uint64_t more = size_blocks(bytes) - size_blocks(inode->touched_bytes);
    int err = pages_charge(inode->fs, more);
    if (err < 0)
        return err;
    uint8_t *grown = realloc(inode->touched, bytes);
    if (grown == NULL) {
        pages_uncharge(inode->fs, more);
        return _ENOMEM;
    }
    memset(grown + inode->touched_bytes, 0, bytes - inode->touched_bytes);
    inode->touched = grown;
    inode->touched_bytes = bytes;
    inode->nodes += more;
    return 0;
}

// Charges the host file's pages from..to (bytes) that are not charged yet.
// Caller holds inode->lock. 0, or a negative errno with what was charged
// before the failure kept.
static int touched_charge_locked(struct tmp_inode *inode, uint64_t from, uint64_t to) {
    uint64_t first = from / TMPFS_BLOCK, end = (to + TMPFS_BLOCK - 1) / TMPFS_BLOCK;
    if (end <= first)
        return 0;
    int grow_err = touched_grow_locked(inode, (end + 7) / 8);
    if (grow_err < 0)
        return grow_err;
    for (uint64_t index = first; index < end; index++) {
        uint8_t bit = (uint8_t) (1u << (index % 8));
        if (inode->touched[index / 8] & bit)
            continue;
        int err = pages_charge(inode->fs, 1);
        if (err < 0)
            return err;
        inode->touched[index / 8] |= bit;
        inode->charged++;
    }
    file_set_size_locked(inode, inode->stat.size);
    return 0;
}

static int tmpfs_charge_write(struct fd *fd, uint64_t offset) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (inode == NULL || !inode->touch_charge)
        return 0;
    lock(&inode->lock);
    int err = touched_charge_locked(inode, offset, offset + 1);
    unlock(&inode->lock);
    return err;
}

// A mapped file (one with a host file) is charged for every page of its
// host file, holes included: stores through a mapping go straight into the
// host file and are never seen, so the host file may only be as long as the
// charge allows. The host file grows only through here, after the charge.
static int file_host_cover_locked(struct tmp_inode *inode, uint64_t length) {
    if (length <= inode->host_length)
        return 0;
    if (inode->touch_charge) {
        // Holes cost nothing: pages are charged when first written.
        if (ftruncate(inode->host_fd, (off_t) length) < 0)
            return errno_map();
        inode->host_length = length;
        return 0;
    }
    uint64_t need = size_blocks(length);
    uint64_t grow = need > inode->charged ? need - inode->charged : 0;
    int err = pages_charge(inode->fs, grow);
    if (err < 0)
        return err;
    if (ftruncate(inode->host_fd, (off_t) length) < 0) {
        err = errno_map();
        pages_uncharge(inode->fs, grow);
        return err;
    }
    inode->charged += grow;
    inode->host_length = length;
    file_set_size_locked(inode, inode->stat.size);
    return 0;
}

// The size change of a mapped file.
static int file_host_resize_locked(struct tmp_inode *inode, uint64_t size) {
    uint64_t old_size = inode->stat.size;
    // A mapped file. The host file never gets shorter, since mappings
    // of it may reach past the new end: a host access past a host
    // file's end raises SIGBUS in the emulator itself (also from a
    // kernel copy into a mapped buffer). The guest's bytes past its end
    // read as zeros instead (Linux sends SIGBUS for them), and the host
    // gets their storage back; the charge stays with the host file.
    uint64_t keep = inode->host_length;
    int err = 0;
    if (size < old_size)
        err = host_zero_range(inode->host_fd, size, keep);
    else if (old_size < keep)
        // Stores through a mapping may have reached past the old end.
        err = host_zero_range(inode->host_fd, old_size, size < keep ? size : keep);
    if (err == 0)
        err = file_host_cover_locked(inode, size);
    if (err < 0)
        return err;
    file_set_size_locked(inode, size);
    return 0;
}

// Changes the size of a regular file. Caller holds inode->lock.
static int file_resize_locked(struct tmp_inode *inode, uint64_t size) {
    uint64_t old_size = inode->stat.size;
    if (size == old_size)
        return 0;
    if (size > (uint64_t) LLONG_MAX / 2)
        return _EFBIG;
    struct tmp_fs *fs = inode->fs;
    uint64_t new_blocks = size_blocks(size);
    if (inode->host_fd >= 0) {
        (void) fs;
        (void) new_blocks;
        return file_host_resize_locked(inode, size);
    }
    if (size < old_size) {
        // Pages past the end go, and the rest of the last page reads as
        // zeros if the file grows again.
        uint64_t nodes = 0;
        uint64_t freed = page_tree_trim(&inode->pages, inode->pages_height, 0, new_blocks, &nodes);
        pages_uncharge(fs, freed + nodes);
        inode->charged -= freed;
        inode->nodes -= nodes;
        if (size % TMPFS_BLOCK != 0) {
            char *page = page_lookup(inode, size / TMPFS_BLOCK);
            if (page != NULL)
                memset(page + size % TMPFS_BLOCK, 0, TMPFS_BLOCK - size % TMPFS_BLOCK);
        }
        if (size == 0) {
            nodes = 0;
            page_tree_trim(&inode->pages, inode->pages_height, 0, 0, &nodes);
            pages_uncharge(fs, nodes);
            inode->nodes -= nodes;
            inode->pages_height = 0;
        }
    }
    // Growing allocates nothing: a hole reads as zeros.
    file_set_size_locked(inode, size);
    return 0;
}

// Makes from..to read as zeros and gives the room of whole pages back. That
// of a mapped file stays charged, as in file_host_resize_locked.
static int file_punch_locked(struct tmp_inode *inode, uint64_t from, uint64_t to) {
    if (inode->host_fd >= 0) {
        uint64_t end = to < inode->host_length ? to : inode->host_length;
        return from < end ? host_zero_range(inode->host_fd, from, end) : 0;
    }
    uint64_t first = size_blocks(from), end = to / TMPFS_BLOCK;
    if (first < end && first < page_tree_span(inode->pages_height)) {
        uint64_t freed = page_tree_punch(&inode->pages, inode->pages_height, 0, first, end);
        pages_uncharge(inode->fs, freed);
        inode->charged -= freed;
    }
    // The ends, inside a page each, or both in one.
    char *page;
    if (from % TMPFS_BLOCK != 0 && (page = page_lookup(inode, from / TMPFS_BLOCK)) != NULL) {
        size_t in = from % TMPFS_BLOCK;
        memset(page + in, 0, to - from < TMPFS_BLOCK - in ? to - from : TMPFS_BLOCK - in);
    }
    if (to % TMPFS_BLOCK != 0 && (from % TMPFS_BLOCK == 0 || to / TMPFS_BLOCK != from / TMPFS_BLOCK) &&
            (page = page_lookup(inode, to / TMPFS_BLOCK)) != NULL)
        memset(page, 0, to % TMPFS_BLOCK);
    file_set_size_locked(inode, inode->stat.size);
    return 0;
}

// Takes the room for from..to. What could be had stays when the rest cannot.
static int file_reserve_locked(struct tmp_inode *inode, uint64_t from, uint64_t to) {
    if (inode->host_fd >= 0) {
        int err = file_host_cover_locked(inode, to);
        if (err == 0 && inode->touch_charge)
            err = touched_charge_locked(inode, from, to);
        return err;
    }
    uint64_t first = from / TMPFS_BLOCK, end = size_blocks(to);
    if (end - first > inode->fs->size_limit / TMPFS_BLOCK)
        return _ENOSPC;
    uint64_t missing = 0;
    for (uint64_t index = first; index < end; index++)
        missing += page_lookup(inode, index) == NULL;
    int err = pages_charge(inode->fs, missing);
    if (err < 0)
        return err;
    for (uint64_t index = first; index < end && missing > 0; index++) {
        void **slot = page_slot(inode, index, &err);
        if (slot == NULL)
            break;
        if (*slot != NULL)
            continue;
        *slot = calloc(1, TMPFS_BLOCK);
        if (*slot == NULL) {
            err = _ENOMEM;
            break;
        }
        inode->charged++;
        missing--;
    }
    pages_uncharge(inode->fs, missing);
    file_set_size_locked(inode, inode->stat.size);
    return err;
}

static ssize_t file_read_locked(struct tmp_inode *inode, void *buf, size_t bufsize, uint64_t off) {
    if (off >= inode->stat.size)
        return 0;
    if (bufsize > inode->stat.size - off)
        bufsize = inode->stat.size - off;
    if (inode->host_fd < 0) {
        size_t done = 0;
        while (done < bufsize) {
            uint64_t pos = off + done;
            size_t in = pos % TMPFS_BLOCK, n = TMPFS_BLOCK - in;
            if (n > bufsize - done)
                n = bufsize - done;
            char *page = page_lookup(inode, pos / TMPFS_BLOCK);
            if (page != NULL)
                memcpy((char *) buf + done, page + in, n);
            else
                memset((char *) buf + done, 0, n);
            done += n;
        }
        return bufsize;
    }
    size_t done = 0;
    while (done < bufsize) {
        ssize_t n = pread(inode->host_fd, (char *) buf + done, bufsize - done, (off_t) (off + done));
        if (n < 0)
            return done > 0 ? (ssize_t) done : errno_map();
        if (n == 0)
            break;
        done += n;
    }
    return done;
}

static ssize_t file_write_locked(struct tmp_inode *inode, const void *buf, size_t bufsize, uint64_t off) {
    if (bufsize == 0)
        return 0;
    if (off + bufsize < off || off + bufsize > (uint64_t) LLONG_MAX / 2)
        return _EFBIG;
    if (inode->host_fd >= 0) {
        // The host file is charged up to its length: only growth costs.
        if (off + bufsize > inode->stat.size) {
            int err = file_host_resize_locked(inode, off + bufsize);
            if (err < 0)
                return err;
        }
        if (inode->touch_charge) {
            int err = touched_charge_locked(inode, off, off + bufsize);
            if (err < 0)
                return err;
        }
        size_t done = 0;
        ssize_t res = 0;
        while (done < bufsize) {
            ssize_t n = pwrite(inode->host_fd, (const char *) buf + done, bufsize - done, (off_t) (off + done));
            if (n < 0) {
                res = errno_map();
                break;
            }
            done += n;
        }
        return done > 0 ? (ssize_t) done : res;
    }
    // Page by page; a page that cannot be had ends the write there, as a
    // short write when something was written.
    size_t done = 0;
    int err = 0;
    while (done < bufsize) {
        uint64_t pos = off + done;
        size_t in = pos % TMPFS_BLOCK, n = TMPFS_BLOCK - in;
        if (n > bufsize - done)
            n = bufsize - done;
        void **slot = page_slot(inode, pos / TMPFS_BLOCK, &err);
        if (slot == NULL)
            break;
        if (*slot == NULL) {
            err = pages_charge(inode->fs, 1);
            if (err < 0)
                break;
            *slot = calloc(1, TMPFS_BLOCK);
            if (*slot == NULL) {
                pages_uncharge(inode->fs, 1);
                err = _ENOMEM;
                break;
            }
            inode->charged++;
        }
        memcpy((char *) *slot + in, (const char *) buf + done, n);
        done += n;
    }
    if (done == 0)
        return err;
    file_set_size_locked(inode, off + done > inode->stat.size ? off + done : inode->stat.size);
    return done;
}

// write(2) on a file that may have seals.
static ssize_t file_write_sealed_locked(struct tmp_inode *inode, const void *buf, size_t bufsize, uint64_t off) {
    if (bufsize > 0 && (inode->seals & (F_SEAL_WRITE_ | F_SEAL_FUTURE_WRITE_)))
        return _EPERM;
    if ((inode->seals & F_SEAL_GROW_) && off + bufsize > inode->stat.size) {
        // A write that begins inside the file ends at its end.
        if (off >= inode->stat.size)
            return _EPERM;
        bufsize = inode->stat.size - off;
    }
    return file_write_locked(inode, buf, bufsize, off);
}

// The first data page at index or after it, UINT64_MAX when there is none: a
// file may have few pages far apart.
static uint64_t page_next(struct tmp_inode *inode, uint64_t index) {
    if (index >= page_tree_span(inode->pages_height))
        return UINT64_MAX;
    return page_tree_next(inode->pages, inode->pages_height, 0, index, true);
}

// Moves a file's data to a host shared-memory file, for mmap. From then on
// every page up to the host file's length is charged, holes included
// (file_host_cover_locked).
static int file_make_host_locked(struct tmp_inode *inode) {
    if (inode->host_fd >= 0)
        return 0;
    int err;
    uint64_t size = inode->stat.size, need = size_blocks(size);
    uint64_t grow = need > inode->charged ? need - inode->charged : 0;
    if (inode->touch_charge) {
        // Only the pages present are charged (already), and marked below.
        grow = 0;
        // The bitmap reaches only as far as the last page present.
        for (uint64_t index = page_next(inode, 0); index < need; index = page_next(inode, index + 1)) {
            err = touched_grow_locked(inode, index / 8 + 1);
            if (err < 0)
                return err;
            inode->touched[index / 8] |= (uint8_t) (1u << (index % 8));
        }
    }
    err = pages_charge(inode->fs, grow);
    if (err < 0)
        return err;
    int host_fd = platform_create_shared_memory_fd(0);
    if (host_fd < 0 || ftruncate(host_fd, (off_t) size) < 0) {
        err = errno_map();
        if (host_fd >= 0)
            close(host_fd);
        pages_uncharge(inode->fs, grow);
        return err;
    }
    for (uint64_t index = page_next(inode, 0); index < need; index = page_next(inode, index + 1)) {
        char *page = page_lookup(inode, index);
        uint64_t at = index * TMPFS_BLOCK;
        size_t length = size - at < TMPFS_BLOCK ? size - at : TMPFS_BLOCK;
        size_t done = 0;
        while (done < length) {
            ssize_t n = pwrite(host_fd, page + done, length - done, (off_t) (at + done));
            if (n < 0) {
                err = errno_map();
                close(host_fd);
                pages_uncharge(inode->fs, grow);
                return err;
            }
            done += n;
        }
    }
    uint64_t nodes = 0;
    page_tree_trim(&inode->pages, inode->pages_height, 0, 0, &nodes);
    pages_uncharge(inode->fs, nodes);
    inode->nodes -= nodes;
    inode->pages = NULL;
    inode->pages_height = 0;
    inode->host_fd = host_fd;
    inode->host_length = size;
    inode->charged += grow;
    file_set_size_locked(inode, size);
    return 0;
}

// Makes the host file of a mapped file at least end bytes long, so that a
// mapping past the file's end has host pages under it and never faults in
// the emulator. They are charged like the rest of the host file: a mapping
// costs its length, and one that does not fit fails.
static int file_host_extend_locked(struct tmp_inode *inode, uint64_t end) {
    return file_host_cover_locked(inode, end);
}

// ======== FIFOS ========

// Caller holds fs->lock.
static int fifo_host_path(struct tmp_inode *inode, char *path, size_t size) {
    struct tmp_fs *fs = inode->fs;
    if (fs->fifo_dir == NULL) {
        const char *base = platform_temp_dir();
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/termios-tmpfs-XXXXXX", base);
        if (mkdtemp(dir) == NULL)
            return errno_map();
        fs->fifo_dir = strdup(dir);
        if (fs->fifo_dir == NULL) {
            rmdir(dir);
            return _ENOMEM;
        }
    }
    snprintf(path, size, "%s/%llu", fs->fifo_dir, (unsigned long long) inode->stat.inode);
    if (!inode->fifo_made) {
        if (mkfifo(path, 0600) < 0 && errno != EEXIST)
            return errno_map();
        inode->fifo_made = true;
    }
    return 0;
}

// ======== FS OPS ========

// A size or count with an optional k, m, g or t suffix, or a percentage of
// RAM ("50%"). Returns false if the text is not one.
static bool parse_amount(const char *text, size_t len, uint64_t ram, bool percent_ok, uint64_t *out) {
    char buf[32];
    if (len == 0 || len >= sizeof(buf))
        return false;
    memcpy(buf, text, len);
    buf[len] = '\0';
    char *end;
    unsigned long long value = strtoull(buf, &end, 0);
    if (end == buf)
        return false;
    uint64_t scale = 1;
    switch (*end) {
    case '\0': break;
    case 'k': case 'K': scale = 1ull << 10; end++; break;
    case 'm': case 'M': scale = 1ull << 20; end++; break;
    case 'g': case 'G': scale = 1ull << 30; end++; break;
    case 't': case 'T': scale = 1ull << 40; end++; break;
    case '%':
        if (!percent_ok || value > 100)
            return false;
        *out = ram / 100 * value;
        return end[1] == '\0';
    default: return false;
    }
    if (*end != '\0' || (value != 0 && scale > UINT64_MAX / value))
        return false;
    *out = value * scale;
    return true;
}

// The options Linux's tmpfs takes: size, nr_inodes, mode, uid and gid.
// Others (such as those mount(8) leaves in the string) are ignored. ram is
// the memory a percentage refers to (tmpfs_memory).
static int parse_options(struct tmp_fs *fs, const char *info, uint64_t ram, struct tmp_inode *root) {
    while (info != NULL && *info != '\0') {
        size_t len = strcspn(info, ",");
        const char *eq = memchr(info, '=', len);
        if (eq != NULL) {
            size_t key_len = eq - info, value_len = len - key_len - 1;
            const char *value = eq + 1;
            uint64_t amount;
#define KEY(k) (key_len == strlen(k) && strncmp(info, k, key_len) == 0)
            if (KEY("size")) {
                if (!parse_amount(value, value_len, ram, true, &amount))
                    return _EINVAL;
                // 0 means unlimited on Linux; here the default.
                // 0 is the default, and nothing larger than it: all
                // mounts share one budget of the same size, so more
                // could never be used.
                fs->size_limit = amount == 0 || amount > ram / 2 ? ram / 2 : amount;
            } else if (KEY("nr_inodes")) {
                if (!parse_amount(value, value_len, ram / TMPFS_BLOCK, true, &amount))
                    return _EINVAL;
                fs->inode_limit = amount == 0 || amount > ram / TMPFS_BLOCK / 2 ?
                    ram / TMPFS_BLOCK / 2 : amount;
            } else if (KEY("mode") || KEY("uid") || KEY("gid")) {
                char buf[16];
                if (value_len == 0 || value_len >= sizeof(buf))
                    return _EINVAL;
                memcpy(buf, value, value_len);
                buf[value_len] = '\0';
                char *end;
                unsigned long number = strtoul(buf, &end, KEY("mode") ? 8 : 10);
                if (*end != '\0')
                    return _EINVAL;
                if (KEY("mode"))
                    root->stat.mode = S_IFDIR | (number & 07777);
                else if (KEY("uid"))
                    root->stat.uid = (uid_t_) number;
                else
                    root->stat.gid = (uid_t_) number;
            }
#undef KEY
        }
        info += len;
        if (*info == ',')
            info++;
    }
    return 0;
}

// The memory a tmpfs's default size and percentages refer to: RAM, or the
// guest memory cap when that is smaller.
static uint64_t tmpfs_memory(uint64_t ram) {
#if ANON_MMAP_LIMIT_PAGES > 0
    uint64_t cap = (uint64_t) ANON_MMAP_LIMIT_PAGES * TMPFS_BLOCK;
    if (ram > cap)
        ram = cap;
#endif
    return ram;
}

static int tmpfs_mount(struct mount *mount) {
    struct tmp_fs *fs = calloc(1, sizeof(struct tmp_fs));
    if (fs == NULL)
        return _ENOMEM;
    lock_init(&fs->lock);
    lock_init(&fs->debt_lock);
    fs->dev = dev_make(0, 0x100 + (mount->id & 0xfff));
    struct platform_sysinfo info = platform_get_sysinfo();
    uint64_t ram = info.totalram * (info.mem_unit ? info.mem_unit : 1);
    if (ram == 0)
        ram = 1ull << 32;
    uint64_t memory = tmpfs_memory(ram);
    fs->size_limit = memory / 2;
    fs->inode_limit = memory / TMPFS_BLOCK / 2;
    struct tmp_inode *root = inode_new(fs, S_IFDIR | 01777);
    if (IS_ERR(root)) {
        free(fs);
        return PTR_ERR(root);
    }
    fs->root = tmp_inode_get(root);
    int err = parse_options(fs, mount->info, memory, root);
    if (err < 0) {
        tmp_inode_put(root);
        free(fs);
        return err;
    }
    mount->data = fs;
    return 0;
}

// The limits only, as on Linux, and none below what is in use.
static int tmpfs_remount(struct mount *mount, const char *info) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    struct platform_sysinfo sys = platform_get_sysinfo();
    uint64_t ram = sys.totalram * (sys.mem_unit ? sys.mem_unit : 1);
    struct tmp_fs wanted = {.size_limit = fs->size_limit, .inode_limit = fs->inode_limit};
    struct tmp_inode root = {};
    int err = parse_options(&wanted, info, tmpfs_memory(ram ? ram : 1ull << 32), &root);
    if (err < 0)
        return err;
    lock(&fs->lock);
    if (wanted.size_limit / TMPFS_BLOCK < fs->blocks_used || wanted.inode_limit < fs->inodes) {
        err = _EINVAL;
    } else {
        fs->size_limit = wanted.size_limit;
        fs->inode_limit = wanted.inode_limit;
    }
    unlock(&fs->lock);
    return err;
}

// Frees the whole tree. Only called once nothing refers to the mount, so no
// descriptor holds an inode or a directory position: every reference left is
// the tree's own.
static int tmpfs_umount(struct mount *mount) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    if (fs == NULL)
        return 0;
    lock(&fs->lock);
    struct tmp_inode *dir = fs->root;
    while (dir != NULL) {
        if (!list_empty(&dir->children)) {
            struct tmp_dirent *d = list_first_entry(&dir->children, struct tmp_dirent, dir_link);
            struct tmp_inode *child = d->inode;
            if (S_ISDIR(child->stat.mode) && !list_empty(&child->children)) {
                dir = child;
                continue;
            }
            d->removed = true;
            d->refcount = 1;
            dirent_put(d);
            continue;
        }
        struct tmp_dirent *up = list_empty(&dir->links) ? NULL :
            list_first_entry(&dir->links, struct tmp_dirent, inode_link);
        dir = up != NULL ? up->dir : NULL;
    }
    tmp_inode_put(fs->root);
    unlock(&fs->lock);
    if (fs->fifo_dir != NULL) {
        rmdir(fs->fifo_dir);
        free(fs->fifo_dir);
    }
    free(fs);
    mount->data = NULL;
    return 0;
}

static int host_open_flags(int flags) {
    int real = 0;
    if (flags & O_WRONLY_) real |= O_WRONLY;
    else if (flags & O_RDWR_) real |= O_RDWR;
    else real |= O_RDONLY;
    if (flags & O_NONBLOCK_) real |= O_NONBLOCK;
    return real | O_CLOEXEC;
}

static struct fd *tmpfs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    struct fd *fd = fd_create(&tmpfs_fdops);
    if (fd == NULL)
        return ERR_PTR(_ENOMEM);
    lock(&fs->lock);
    struct tmp_inode *inode;
    int err = 0;
    if (flags & O_CREAT_) {
        char name[MAX_NAME + 1];
        struct tmp_inode *dir = walk_parent(fs, path, name);
        if (dir == ERR_PTR(_EBUSY)) {
            inode = fs->root; // the mount's root exists
        } else if (IS_ERR(dir)) {
            err = PTR_ERR(dir);
            goto fail;
        } else {
            struct tmp_dirent *d = dir_find(dir, name);
            inode = d ? d->inode : NULL;
        }
        if (inode != NULL && (flags & O_EXCL_)) {
            err = _EEXIST;
            goto fail;
        }
        if (inode == NULL) {
            mode_t_ new_mode = S_IFREG | (mode & 07777);
            uid_t_ gid = new_file_gid(dir->stat.mode, dir->stat.gid, &new_mode);
            inode = inode_new(fs, new_mode);
            if (IS_ERR(inode)) {
                err = PTR_ERR(inode);
                goto fail;
            }
            inode->stat.gid = gid;
            tmp_inode_get(inode);
            err = dir_link(dir, name, inode);
            tmp_inode_put(inode);
            if (err < 0)
                goto fail;
        }
    } else {
        inode = walk(fs, path);
        if (IS_ERR(inode)) {
            err = PTR_ERR(inode);
            goto fail;
        }
    }
    tmp_inode_get(inode);
    mode_t_ type = inode->stat.mode & S_IFMT;
    if (type == S_IFREG && (flags & O_TRUNC_) && (flags & (O_WRONLY_ | O_RDWR_)) && !(flags & O_PATH_)) {
        // Permission is checked by the caller after open; do it here first
        // so that a refused open truncates nothing.
        if (!inode_may(inode, AC_W)) {
            err = _EACCES;
            goto fail_inode;
        }
        lock(&inode->lock);
        if ((inode->seals & F_SEAL_SHRINK_) && inode->stat.size != 0)
            err = _EPERM;
        else
            err = file_resize_locked(inode, 0);
        if (err == 0)
            inode_touch_locked(inode, TOUCH_M | TOUCH_C);
        unlock(&inode->lock);
        if (err < 0)
            goto fail_inode;
    }
    char fifo_path[PATH_MAX];
    bool open_fifo = type == S_IFIFO && !(flags & O_PATH_) && !(flags & O_DIRECTORY_);
    if (open_fifo) {
        err = fifo_host_path(inode, fifo_path, sizeof(fifo_path));
        if (err < 0)
            goto fail_inode;
    }
    fd->tmpfs.inode = inode;
    fd->tmpfs.dir_pos = NULL;
    fd->tmpfs.flock = FLOCK_NONE;
    unlock(&fs->lock);

    if (open_fifo) {
        // Without the lock: opening a FIFO waits for the other end.
        int host = open(fifo_path, host_open_flags(flags));
        if (host < 0) {
            err = errno_map();
            lock(&fs->lock);
            tmp_inode_put(inode);
            unlock(&fs->lock);
            free(fd);
            return ERR_PTR(err);
        }
        fd->ops = &realfs_fdops;
        fd->real_fd = host;
        fd->dir = NULL;
    }
    return fd;

fail_inode:
    tmp_inode_put(inode);
fail:
    unlock(&fs->lock);
    free(fd);
    return ERR_PTR(err);
}

// O_TMPFILE. With O_EXCL the file never gets a name.
static struct fd *tmpfs_open_nameless(struct mount *mount, const char *path, int flags, int mode) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    struct fd *fd = fd_create(&tmpfs_fdops);
    if (fd == NULL)
        return ERR_PTR(_ENOMEM);
    char name[MAX_PATH + 64];
    lock(&fs->lock);
    struct tmp_inode *dir = walk(fs, path), *inode = NULL;
    int err = IS_ERR(dir) ? PTR_ERR(dir) : !S_ISDIR(dir->stat.mode) ? _ENOTDIR :
        !inode_may(dir, AC_W | AC_X) ? _EACCES : build_path(fs, dir, name, MAX_PATH);
    if (err == 0) {
        mode_t_ new_mode = S_IFREG | (mode & 07777);
        uid_t_ gid = new_file_gid(dir->stat.mode, dir->stat.gid, &new_mode);
        inode = inode_new(fs, new_mode);
        if (IS_ERR(inode)) {
            err = PTR_ERR(inode);
        } else {
            inode->stat.gid = gid;
            inode->stat.nlink = 0;
            inode->nameless = !(flags & O_EXCL_);
            tmp_inode_get(inode);
            // What /proc/PID/fd shows of it.
            size_t n = strlen(name);
            snprintf(name + n, sizeof(name) - n, "/#%llu (deleted)", (unsigned long long) inode->stat.inode);
            if (strlen(name) < MAX_PATH && meta_charge(fs, strlen(name) + 1) == 0) {
                inode->deleted_path = strdup(name);
                if (inode->deleted_path == NULL)
                    meta_uncharge(fs, strlen(name) + 1);
            }
        }
    }
    unlock(&fs->lock);
    if (err < 0) {
        free(fd);
        return ERR_PTR(err);
    }
    fd->tmpfs.inode = inode;
    fd->tmpfs.dir_pos = NULL;
    fd->tmpfs.flock = FLOCK_NONE;
    return fd;
}

static void stat_copy(struct tmp_inode *inode, struct statbuf *stat) {
    lock(&inode->lock);
    *stat = inode->stat;
    unlock(&inode->lock);
    if (!S_ISREG(stat->mode))
        stat->blocks = 0;
}

static int tmpfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = walk(fs, path);
    if (!IS_ERR(inode))
        stat_copy(inode, stat);
    unlock(&fs->lock);
    return IS_ERR(inode) ? PTR_ERR(inode) : 0;
}

static int tmpfs_fstat(struct fd *fd, struct statbuf *stat) {
    stat_copy(fd->tmpfs.inode, stat);
    return 0;
}

static void flock_release(struct fd *fd);

static int tmpfs_close(struct fd *fd) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (inode == NULL)
        return 0;
    flock_release(fd);
    struct tmp_fs *fs = inode->fs;
    lock(&fs->lock);
    if (fd->tmpfs.dir_pos != NULL)
        dirent_put(fd->tmpfs.dir_pos);
    fd->tmpfs.dir_pos = NULL;
    tmp_inode_put(inode);
    fd->tmpfs.inode = NULL;
    unlock(&fs->lock);
    return 0;
}

// Makes a new inode at path. Caller has nothing locked.
static int make_node(struct mount *mount, const char *path, mode_t_ mode, const char *target, dev_t_ rdev) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    char name[MAX_NAME + 1];
    struct tmp_inode *dir = walk_parent(fs, path, name);
    int err;
    if (dir == ERR_PTR(_EBUSY)) {
        err = _EEXIST;
        goto out;
    }
    if (IS_ERR(dir)) {
        err = PTR_ERR(dir);
        goto out;
    }
    if (dir_find(dir, name) != NULL) {
        err = _EEXIST;
        goto out;
    }
    uid_t_ gid = new_file_gid(dir->stat.mode, dir->stat.gid, &mode);
    struct tmp_inode *inode = inode_new(fs, mode);
    if (IS_ERR(inode)) {
        err = PTR_ERR(inode);
        goto out;
    }
    inode->stat.gid = gid;
    tmp_inode_get(inode);
    inode->stat.rdev = rdev;
    if (target != NULL) {
        err = meta_charge(fs, strlen(target) + 1);
        if (err < 0) {
            tmp_inode_put(inode);
            goto out;
        }
        inode->target = strdup(target);
        inode->stat.size = strlen(target);
        if (inode->target == NULL) {
            meta_uncharge(fs, strlen(target) + 1);
            tmp_inode_put(inode);
            err = _ENOMEM;
            goto out;
        }
    }
    err = dir_link(dir, name, inode);
    if (err == 0 && S_ISDIR(mode))
        inode_add_nlink(dir, 1);
    tmp_inode_put(inode);
out:
    unlock(&fs->lock);
    return err;
}

static int tmpfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    return make_node(mount, path, S_IFDIR | (mode & 07777), NULL, 0);
}

static int tmpfs_symlink(struct mount *mount, const char *target, const char *link) {
    if (strlen(target) >= MAX_PATH)
        return _ENAMETOOLONG;
    return make_node(mount, link, S_IFLNK | 0777, target, 0);
}

static int tmpfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    mode_t_ type = mode & S_IFMT;
    if (type == 0)
        type = S_IFREG;
    switch (type) {
    case S_IFREG: case S_IFIFO: case S_IFSOCK:
        dev = 0;
        break;
    case S_IFCHR: case S_IFBLK:
        break;
    default:
        return _EINVAL;
    }
    return make_node(mount, path, type | (mode & 07777), NULL, dev);
}

static ssize_t tmpfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = walk(fs, path);
    ssize_t res;
    if (IS_ERR(inode)) {
        res = PTR_ERR(inode);
    } else if (!S_ISLNK(inode->stat.mode)) {
        res = _EINVAL;
    } else {
        size_t n = strlen(inode->target);
        if (n > bufsize)
            n = bufsize;
        memcpy(buf, inode->target, n);
        res = n;
        lock(&inode->lock);
        inode_accessed_locked(inode, mount, 0);
        unlock(&inode->lock);
    }
    unlock(&fs->lock);
    return res;
}

static int tmpfs_link(struct mount *mount, const char *src, const char *dst) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    int err;
    struct tmp_inode *inode = walk(fs, src);
    if (IS_ERR(inode)) {
        err = PTR_ERR(inode);
        goto out;
    }
    if (S_ISDIR(inode->stat.mode)) {
        err = _EPERM;
        goto out;
    }
    char name[MAX_NAME + 1];
    struct tmp_inode *dir = walk_parent(fs, dst, name);
    if (dir == ERR_PTR(_EBUSY)) {
        err = _EEXIST;
        goto out;
    }
    if (IS_ERR(dir)) {
        err = PTR_ERR(dir);
        goto out;
    }
    if (dir_find(dir, name) != NULL) {
        err = _EEXIST;
        goto out;
    }
    err = dir_link(dir, name, inode);
    if (err == 0)
        inode_add_nlink(inode, 1);
out:
    unlock(&fs->lock);
    return err;
}

bool tmpfs_is_nameless(struct fd *fd) {
    if (fd->ops != &tmpfs_fdops || !S_ISREG(fd->tmpfs.inode->stat.mode))
        return false;
    struct statbuf stat;
    stat_copy(fd->tmpfs.inode, &stat);
    return stat.nlink == 0;
}

int tmpfs_link_open(struct fd *fd, const char *dst) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    struct tmp_fs *fs = inode->fs;
    char name[MAX_NAME + 1];
    lock(&fs->lock);
    struct tmp_inode *dir = walk_parent(fs, dst, name);
    int err = dir == ERR_PTR(_EBUSY) ? _EEXIST : IS_ERR(dir) ? PTR_ERR(dir) :
        dir_find(dir, name) != NULL ? _EEXIST : !inode->nameless ? _ENOENT : dir_link(dir, name, inode);
    if (err == 0) {
        inode->nameless = false;
        inode_add_nlink(inode, 1);
        // Its place is that name's from now on, also once it is deleted.
        if (inode->deleted_path != NULL) {
            meta_uncharge(fs, strlen(inode->deleted_path) + 1);
            free(inode->deleted_path);
            inode->deleted_path = NULL;
        }
    }
    unlock(&fs->lock);
    return err;
}

// Inode numbers are never given twice (inode_new): they need no key.
static int tmpfs_handle_key(struct fd *UNUSED(fd), uint64_t *key) {
    *key = 0;
    return 0;
}

static int tmpfs_handle_path(struct mount *mount, ino_t number, char *path) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    int err = fs->root->stat.inode == number ? 0 : _ENOENT;
    path[0] = '\0';
    // Through every directory and its entries, and up again by the entry that
    // names the directory.
    struct tmp_inode *dir = fs->root;
    struct list *at = dir->children.next;
    while (err < 0) {
        if (at == &dir->children) {
            if (dir == fs->root)
                break;
            struct tmp_dirent *up = inode_name(dir);
            if (up == NULL)
                break;
            dir = up->dir;
            at = up->dir_link.next;
            continue;
        }
        struct tmp_dirent *entry = list_entry(at, struct tmp_dirent, dir_link);
        at = at->next;
        if (entry->removed)
            continue;
        if (entry->inode->stat.inode == number) {
            err = build_path(fs, entry->inode, path, MAX_PATH);
            break;
        }
        if (S_ISDIR(entry->inode->stat.mode)) {
            dir = entry->inode;
            at = dir->children.next;
        }
    }
    unlock(&fs->lock);
    return err;
}

static int tmpfs_unlink(struct mount *mount, const char *path) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    int err;
    char name[MAX_NAME + 1];
    struct tmp_inode *dir = walk_parent(fs, path, name);
    if (dir == ERR_PTR(_EBUSY)) {
        err = _EISDIR;
        goto out;
    }
    if (IS_ERR(dir)) {
        err = PTR_ERR(dir);
        goto out;
    }
    struct tmp_dirent *d = dir_find(dir, name);
    if (d == NULL) {
        err = _ENOENT;
        goto out;
    }
    if (S_ISDIR(d->inode->stat.mode)) {
        err = _EISDIR;
        goto out;
    }
    if ((err = sticky_check(dir, d->inode)) < 0)
        goto out;
    dir_unlink(d);
    err = 0;
out:
    unlock(&fs->lock);
    return err;
}

static int tmpfs_rmdir(struct mount *mount, const char *path) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    int err;
    char name[MAX_NAME + 1];
    struct tmp_inode *dir = walk_parent(fs, path, name);
    if (IS_ERR(dir)) {
        err = PTR_ERR(dir);
        goto out;
    }
    struct tmp_dirent *d = dir_find(dir, name);
    if (d == NULL) {
        err = _ENOENT;
        goto out;
    }
    if (!S_ISDIR(d->inode->stat.mode)) {
        err = _ENOTDIR;
        goto out;
    }
    if (!dir_is_empty(d->inode)) {
        err = _ENOTEMPTY;
        goto out;
    }
    if ((err = sticky_check(dir, d->inode)) < 0)
        goto out;
    dir_unlink(d);
    err = 0;
out:
    unlock(&fs->lock);
    return err;
}

static int tmpfs_rename2(struct mount *mount, const char *src, const char *dst, int flags);

// RENAME_EXCHANGE: the two entries trade inodes. Caller holds fs->lock.
static int tmp_exchange(struct tmp_fs *fs, struct tmp_dirent *a, struct tmp_dirent *b) {
    if (a->inode == b->inode)
        return 0;
    int err;
    if ((err = sticky_check(a->dir, a->inode)) < 0 || (err = sticky_check(b->dir, b->inode)) < 0)
        return err;
    struct tmp_inode *a_dir = a->dir, *b_dir = b->dir, *a_inode = a->inode, *b_inode = b->inode;
    struct tmp_dirent *new_a = dirent_new(fs, a->name);
    if (IS_ERR(new_a))
        return PTR_ERR(new_a);
    struct tmp_dirent *new_b = dirent_new(fs, b->name);
    if (IS_ERR(new_b)) {
        free(new_a);
        meta_uncharge(fs, sizeof(struct tmp_dirent));
        return PTR_ERR(new_b);
    }
    tmp_inode_get(a_dir);
    tmp_inode_get(b_dir);
    dir_insert(a_dir, new_a, b_inode);
    dir_insert(b_dir, new_b, a_inode);
    struct tmp_dirent *old[] = {a, b};
    for (int i = 0; i < 2; i++) {
        old[i]->removed = true;
        fs->names--;
        dir_size_add(old[i]->dir, -1);
        dirent_put(old[i]);
    }
    if (a_dir != b_dir) {
        if (S_ISDIR(a_inode->stat.mode)) {
            inode_add_nlink(a_dir, -1);
            inode_add_nlink(b_dir, 1);
        }
        if (S_ISDIR(b_inode->stat.mode)) {
            inode_add_nlink(b_dir, -1);
            inode_add_nlink(a_dir, 1);
        }
    }
    inode_touch(a_inode, TOUCH_C);
    inode_touch(b_inode, TOUCH_C);
    tmp_inode_put(a_dir);
    tmp_inode_put(b_dir);
    return 0;
}

static int tmpfs_rename(struct mount *mount, const char *src, const char *dst) {
    return tmpfs_rename2(mount, src, dst, 0);
}

static int tmpfs_rename2(struct mount *mount, const char *src, const char *dst, int flags) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    int err;
    char src_name[MAX_NAME + 1], dst_name[MAX_NAME + 1];
    struct tmp_inode *src_dir = walk_parent(fs, src, src_name);
    if (IS_ERR(src_dir)) {
        err = PTR_ERR(src_dir);
        goto out;
    }
    struct tmp_dirent *from = dir_find(src_dir, src_name);
    if (from == NULL) {
        err = _ENOENT;
        goto out;
    }
    struct tmp_inode *dst_dir = walk_parent(fs, dst, dst_name);
    if (IS_ERR(dst_dir)) {
        err = PTR_ERR(dst_dir);
        goto out;
    }
    struct tmp_inode *inode = from->inode;
    bool is_dir = S_ISDIR(inode->stat.mode);
    struct tmp_dirent *to = dir_find(dst_dir, dst_name);
    if ((flags & RENAME_NOREPLACE_) && to != NULL) {
        err = _EEXIST;
        goto out;
    }
    if (flags & RENAME_EXCHANGE_) {
        err = to != NULL ? tmp_exchange(fs, from, to) : _ENOENT;
        goto out;
    }
    // Two names of one file: nothing to do.
    if (to != NULL && to->inode == inode) {
        err = 0;
        goto out;
    }
    if (is_dir) {
        // Not into itself or below it.
        for (struct tmp_inode *p = dst_dir; p != fs->root; ) {
            if (p == inode) {
                err = _EINVAL;
                goto out;
            }
            struct tmp_dirent *up = inode_name(p);
            if (up == NULL)
                break;
            p = up->dir;
        }
    }
    if (to != NULL) {
        bool to_dir = S_ISDIR(to->inode->stat.mode);
        if (is_dir && !to_dir) {
            err = _ENOTDIR;
            goto out;
        }
        if (!is_dir && to_dir) {
            err = _EISDIR;
            goto out;
        }
        if (to_dir && !dir_is_empty(to->inode)) {
            err = _ENOTEMPTY;
            goto out;
        }
        if ((err = sticky_check(dst_dir, to->inode)) < 0)
            goto out;
    }
    if ((err = sticky_check(src_dir, inode)) < 0)
        goto out;
    // A directory that moves gets a new "..": it needs write permission on
    // itself, as on Linux.
    if (is_dir && src_dir != dst_dir && !inode_may(inode, AC_W)) {
        err = _EACCES;
        goto out;
    }

    // Allocate first: nothing can fail once the old target is gone.
    struct tmp_dirent *entry = dirent_new(fs, dst_name);
    if (IS_ERR(entry)) {
        err = PTR_ERR(entry);
        goto out;
    }
    tmp_inode_get(inode);
    if (to != NULL)
        dir_unlink(to);
    dir_insert(dst_dir, entry, inode);
    // The old entry goes without changing link counts: the inode keeps the
    // one the new entry took over.
    from->removed = true;
    fs->names--;
    dir_size_add(src_dir, -1);
    dirent_put(from);
    if (is_dir && src_dir != dst_dir) {
        inode_add_nlink(src_dir, -1);
        inode_add_nlink(dst_dir, 1);
    }
    inode_touch(inode, TOUCH_C);
    tmp_inode_put(inode);
    err = 0;
out:
    unlock(&fs->lock);
    return err;
}

static int setattr_inode(struct tmp_inode *inode, struct attr attr, struct fd *fd) {
    lock(&inode->lock);
    int err = 0;
    switch (attr.type) {
    case attr_uid:
    case attr_gid: {
        uid_t_ *field = attr.type == attr_uid ? &inode->stat.uid : &inode->stat.gid;
        uid_t_ value = attr.type == attr_uid ? attr.uid : attr.gid;
        // The owner may give the file to one of its groups; only root may
        // do anything else.
        if ((err = setattr_check(inode->stat.uid, inode->stat.gid, &attr)) < 0)
            break;
        *field = value;
        inode->stat.mode = setattr_chown_mode(inode->stat.mode);
        inode_touch_locked(inode, TOUCH_C);
        break;
    }
    case attr_mode:
        if ((err = setattr_check(inode->stat.uid, inode->stat.gid, &attr)) < 0)
            break;
        inode->stat.mode = (inode->stat.mode & S_IFMT) | (attr.mode & 07777);
        inode_touch_locked(inode, TOUCH_C);
        break;
    case attr_kill_priv:
        inode->stat.mode = setattr_chown_mode(inode->stat.mode);
        inode_touch_locked(inode, TOUCH_C);
        break;
    case attr_size:
        if (S_ISDIR(inode->stat.mode)) {
            err = _EISDIR;
            break;
        }
        if (!S_ISREG(inode->stat.mode) || attr.size < 0) {
            err = _EINVAL;
            break;
        }
        // An open file was checked when it was opened: ftruncate asks for one
        // open for writing, and O_TRUNC works with O_RDONLY too.
        if (fd == NULL && access_check(&inode->stat, AC_W) < 0) {
            err = _EACCES;
            break;
        }
        if (((inode->seals & F_SEAL_SHRINK_) && (uint64_t) attr.size < inode->stat.size) ||
                ((inode->seals & F_SEAL_GROW_) && (uint64_t) attr.size > inode->stat.size)) {
            err = _EPERM;
            break;
        }
        err = file_resize_locked(inode, (uint64_t) attr.size);
        if (err == 0)
            inode_touch_locked(inode, TOUCH_M | TOUCH_C);
        break;
    }
    unlock(&inode->lock);
    return err;
}

static int tmpfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = walk(fs, path);
    int err = IS_ERR(inode) ? PTR_ERR(inode) : setattr_inode(inode, attr, NULL);
    unlock(&fs->lock);
    return err;
}

static int tmpfs_fsetattr(struct fd *fd, struct attr attr) {
    return setattr_inode(fd->tmpfs.inode, attr, fd);
}

static void set_time(dword_t *sec, dword_t *nsec, struct timespec t) {
    if (t.tv_nsec == UTIME_OMIT_)
        return;
    if (t.tv_nsec == UTIME_NOW_) {
        stat_set_now(sec, nsec);
        return;
    }
    *sec = (dword_t) t.tv_sec;
    *nsec = (dword_t) t.tv_nsec;
}

static int inode_utime(struct tmp_inode *inode, struct timespec atime, struct timespec mtime) {
    int err = 0;
    lock(&inode->lock);
    // Setting both times to now needs write access; anything else, ownership.
    bool only_now = atime.tv_nsec == UTIME_NOW_ && mtime.tv_nsec == UTIME_NOW_;
    if (!fs_superuser() && current->fsuid != inode->stat.uid &&
            (!only_now || access_check(&inode->stat, AC_W) < 0)) {
        err = only_now ? _EACCES : _EPERM;
    } else if (atime.tv_nsec != UTIME_OMIT_ || mtime.tv_nsec != UTIME_OMIT_) {
        set_time(&inode->stat.atime, &inode->stat.atime_nsec, atime);
        set_time(&inode->stat.mtime, &inode->stat.mtime_nsec, mtime);
        inode_touch_locked(inode, TOUCH_C);
    }
    unlock(&inode->lock);
    return err;
}

static int tmpfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = walk(fs, path);
    int err = IS_ERR(inode) ? PTR_ERR(inode) : inode_utime(inode, atime, mtime);
    unlock(&fs->lock);
    return err;
}

static int tmpfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct tmp_fs *fs = tmp_fs_of(fd->mount);
    lock(&fs->lock);
    int err = inode_utime(fd->tmpfs.inode, atime, mtime);
    unlock(&fs->lock);
    return err;
}

// ======== EXTENDED ATTRIBUTES ========

// The inode of a call: the open file's, or path's, which must let the caller
// at the attribute name (NULL for all of them). Caller holds fs->lock.
static struct tmp_inode *xattr_inode(struct tmp_fs *fs, const char *path, struct fd *fd, const char *name, bool write) {
    if (fd != NULL)
        return fd->tmpfs.inode;
    struct tmp_inode *inode = walk(fs, path);
    if (IS_ERR(inode) || name == NULL)
        return inode;
    struct statbuf stat;
    stat_copy(inode, &stat);
    int err = xattr_check(stat.mode, stat.uid, stat.gid, name, write);
    return err < 0 ? ERR_PTR(err) : inode;
}

// The pointer to the attribute, or to the NULL at the end of the list.
static struct tmp_xattr **xattr_find(struct tmp_inode *inode, const char *name) {
    struct tmp_xattr **at = &inode->xattrs;
    while (*at != NULL && strcmp((*at)->data, name) != 0)
        at = &(*at)->next;
    return at;
}

static ssize_t tmpfs_getxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, void *value,
        size_t size) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = xattr_inode(fs, path, fd, name, false);
    ssize_t res;
    if (IS_ERR(inode)) {
        res = PTR_ERR(inode);
    } else {
        struct tmp_xattr *xattr = *xattr_find(inode, name);
        res = xattr == NULL ? _ENODATA : size != 0 && xattr->size > size ? _ERANGE : (ssize_t) xattr->size;
        if (res > 0 && size != 0)
            memcpy(value, xattr->data + xattr->name_len, xattr->size);
    }
    unlock(&fs->lock);
    return res;
}

static ssize_t tmpfs_listxattr(struct mount *mount, const char *path, struct fd *fd, char *list, size_t size) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = xattr_inode(fs, path, fd, NULL, false);
    ssize_t res = IS_ERR(inode) ? PTR_ERR(inode) : 0;
    for (struct tmp_xattr *xattr = res == 0 ? inode->xattrs : NULL; xattr != NULL; xattr = xattr->next) {
        if (!xattr_listed(xattr->data))
            continue;
        if (size != 0) {
            if (res + xattr->name_len > size) {
                res = _ERANGE;
                break;
            }
            memcpy(list + res, xattr->data, xattr->name_len);
        }
        res += (ssize_t) xattr->name_len;
    }
    unlock(&fs->lock);
    return res;
}

// Caller holds fs->lock.
static int xattr_set_locked(struct tmp_inode *inode, const char *name, const void *value, size_t size, int flags) {
    struct tmp_xattr **at = xattr_find(inode, name), *old = *at;
    if (old != NULL && (flags & XATTR_CREATE_))
        return _EEXIST;
    if (old == NULL && (flags & XATTR_REPLACE_))
        return _ENODATA;
    size_t name_len = strlen(name) + 1;
    if (old == NULL) {
        size_t names = name_len;
        for (struct tmp_xattr *xattr = inode->xattrs; xattr != NULL; xattr = xattr->next)
            names += xattr->name_len;
        if (names > XATTR_LIST_MAX_)
            return _ENOSPC;
    }
    // Both are there for a moment, so both are charged.
    int err = meta_charge(inode->fs, sizeof(struct tmp_xattr) + name_len + size);
    if (err < 0)
        return err;
    struct tmp_xattr *xattr = malloc(sizeof(struct tmp_xattr) + name_len + size);
    if (xattr == NULL) {
        meta_uncharge(inode->fs, sizeof(struct tmp_xattr) + name_len + size);
        return _ENOMEM;
    }
    xattr->name_len = name_len;
    xattr->size = size;
    memcpy(xattr->data, name, name_len);
    if (size != 0)
        memcpy(xattr->data + name_len, value, size);
    xattr->next = old != NULL ? old->next : NULL;
    *at = xattr;
    if (old != NULL) {
        meta_uncharge(inode->fs, xattr_bytes(old));
        free(old);
    }
    inode_touch(inode, TOUCH_C);
    return 0;
}

static int tmpfs_setxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, const void *value,
        size_t size, int flags) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = xattr_inode(fs, path, fd, name, true);
    int err = IS_ERR(inode) ? PTR_ERR(inode) : xattr_set_locked(inode, name, value, size, flags);
    unlock(&fs->lock);
    return err;
}

static int tmpfs_removexattr(struct mount *mount, const char *path, struct fd *fd, const char *name) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    struct tmp_inode *inode = xattr_inode(fs, path, fd, name, true);
    int err = IS_ERR(inode) ? PTR_ERR(inode) : 0;
    if (err == 0) {
        struct tmp_xattr **at = xattr_find(inode, name), *xattr = *at;
        if (xattr == NULL) {
            err = _ENODATA;
        } else {
            *at = xattr->next;
            meta_uncharge(fs, xattr_bytes(xattr));
            free(xattr);
            inode_touch(inode, TOUCH_C);
        }
    }
    unlock(&fs->lock);
    return err;
}

static int tmpfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct tmp_fs *fs = tmp_fs_of(mount);
    lock(&fs->lock);
    uint64_t inodes = fs->inodes;
    unlock(&fs->lock);
    uint64_t blocks = fs->size_limit / TMPFS_BLOCK;
    uint64_t used = atomic_load(&fs->blocks_used);
    stat->type = TMPFS_MAGIC;
    stat->bsize = TMPFS_BLOCK;
    stat->frsize = TMPFS_BLOCK;
    stat->blocks = blocks;
    stat->bfree = stat->bavail = used < blocks ? blocks - used : 0;
    stat->files = fs->inode_limit;
    stat->ffree = inodes < fs->inode_limit ? fs->inode_limit - inodes : 0;
    stat->namelen = MAX_NAME - 1;
    stat->fsid = fs->dev;
    return 0;
}

static int tmpfs_getpath(struct fd *fd, char *buf) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    struct tmp_fs *fs = inode->fs;
    lock(&fs->lock);
    int err = build_path(fs, inode, buf, MAX_PATH);
    if (err == _ENOENT && inode->deleted_path != NULL) {
        strcpy(buf, inode->deleted_path);
        err = 0;
    }
    unlock(&fs->lock);
    return err;
}

// ======== FLOCK ========

static void flock_release(struct fd *fd) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (fd->tmpfs.flock == FLOCK_NONE)
        return;
    lock(&inode->lock);
    if (fd->tmpfs.flock == FLOCK_SHARED)
        inode->flock_shared--;
    else
        inode->flock_exclusive = false;
    fd->tmpfs.flock = FLOCK_NONE;
    notify(&inode->flock_cond);
    unlock(&inode->lock);
}

// flock(2): locks belong to the open file description.
static int tmpfs_flock(struct fd *fd, int operation) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    int want = operation & ~LOCK_NB_;
    if (want == LOCK_UN_) {
        flock_release(fd);
        return 0;
    }
    if (want != LOCK_SH_ && want != LOCK_EX_)
        return _EINVAL;
    int mode = want == LOCK_SH_ ? FLOCK_SHARED : FLOCK_EXCLUSIVE;
    lock(&inode->lock);
    if (fd->tmpfs.flock == mode) {
        unlock(&inode->lock);
        return 0;
    }
    // Converting drops the old lock first, as Linux does.
    if (fd->tmpfs.flock == FLOCK_SHARED)
        inode->flock_shared--;
    else if (fd->tmpfs.flock == FLOCK_EXCLUSIVE)
        inode->flock_exclusive = false;
    fd->tmpfs.flock = FLOCK_NONE;
    notify(&inode->flock_cond);
    int err = 0;
    for (;;) {
        bool busy = inode->flock_exclusive || (mode == FLOCK_EXCLUSIVE && inode->flock_shared > 0);
        if (!busy)
            break;
        if (operation & LOCK_NB_) {
            err = _EAGAIN; // EWOULDBLOCK
            break;
        }
        err = wait_for(&inode->flock_cond, &inode->lock, NULL);
        if (err < 0)
            break;
    }
    if (err == 0) {
        if (mode == FLOCK_SHARED)
            inode->flock_shared++;
        else
            inode->flock_exclusive = true;
        fd->tmpfs.flock = mode;
    }
    unlock(&inode->lock);
    return err;
}

// ======== FD OPS ========

static ssize_t tmpfs_pread(struct fd *fd, void *buf, size_t bufsize, off_t off) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (S_ISDIR(inode->stat.mode))
        return _EISDIR;
    if (off < 0)
        return _EINVAL;
    lock(&inode->lock);
    ssize_t res = file_read_locked(inode, buf, bufsize, (uint64_t) off);
    if (res > 0)
        inode_accessed_locked(inode, fd_mount(fd), fd->flags);
    unlock(&inode->lock);
    return res;
}

static ssize_t tmpfs_pwrite(struct fd *fd, const void *buf, size_t bufsize, off_t off) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (S_ISDIR(inode->stat.mode))
        return _EISDIR;
    if (off < 0)
        return _EINVAL;
    lock(&inode->lock);
    // At the end with O_APPEND, whatever the offset, as on Linux.
    if (fd->flags & O_APPEND_)
        off = (off_t) inode->stat.size;
    ssize_t res = file_write_sealed_locked(inode, buf, bufsize, (uint64_t) off);
    if (res > 0)
        inode_touch_locked(inode, TOUCH_M | TOUCH_C);
    unlock(&inode->lock);
    return res;
}

static ssize_t tmpfs_read(struct fd *fd, void *buf, size_t bufsize) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (S_ISDIR(inode->stat.mode))
        return _EISDIR;
    lock(&inode->lock);
    ssize_t res = file_read_locked(inode, buf, bufsize, fd->offset);
    if (res > 0) {
        fd->offset += res;
        inode_accessed_locked(inode, fd_mount(fd), fd->flags);
    }
    unlock(&inode->lock);
    return res;
}

static ssize_t tmpfs_write(struct fd *fd, const void *buf, size_t bufsize) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (S_ISDIR(inode->stat.mode))
        return _EISDIR;
    lock(&inode->lock);
    if (fd->flags & O_APPEND_)
        fd->offset = inode->stat.size;
    ssize_t res = file_write_sealed_locked(inode, buf, bufsize, fd->offset);
    if (res > 0) {
        fd->offset += res;
        inode_touch_locked(inode, TOUCH_M | TOUCH_C);
    }
    unlock(&inode->lock);
    return res;
}

static int tmpfs_fallocate(struct fd *fd, int mode, off_t_ offset, off_t_ len) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    uint64_t from = (uint64_t) offset, to = from + (uint64_t) len;
    if (to > (uint64_t) LLONG_MAX / 2)
        return _EFBIG;
    lock(&inode->lock);
    int err = mode & (FALLOC_FL_PUNCH_HOLE_ | FALLOC_FL_ZERO_RANGE_) ?
        file_punch_locked(inode, from, to) : file_reserve_locked(inode, from, to);
    if (err == 0)
        inode_touch_locked(inode, mode != 0 ? TOUCH_M | TOUCH_C : TOUCH_C);
    unlock(&inode->lock);
    return err;
}

// SEEK_DATA and SEEK_HOLE: where the next data or hole from off on begins. The
// end of the file counts as a hole.
static off_t_ file_seek_data(struct tmp_inode *inode, off_t_ off, bool data) {
    lock(&inode->lock);
    off_t_ size = (off_t_) inode->stat.size, found = _ENXIO;
    if (off >= 0 && off < size) {
        if (inode->host_fd >= 0) {
#if defined(__linux__)
            found = lseek(inode->host_fd, (off_t) off, data ? LSEEK_DATA : LSEEK_HOLE);
#elif defined(SEEK_DATA) && defined(SEEK_HOLE)
            found = lseek(inode->host_fd, (off_t) off, data ? SEEK_DATA : SEEK_HOLE);
#else
            found = -1, errno = EINVAL;
#endif
            // A host that cannot tell: all of it is data.
            if (found < 0)
                found = errno == ENXIO ? (data ? _ENXIO : size) : data ? off : size;
        } else {
            uint64_t index = (uint64_t) off / TMPFS_BLOCK, next = UINT64_MAX;
            if (index < page_tree_span(inode->pages_height))
                next = page_tree_next(inode->pages, inode->pages_height, 0, index, data);
            // Past the last page of the tree all is hole.
            if (!data && next == UINT64_MAX) {
                uint64_t span = page_tree_span(inode->pages_height);
                next = index > span ? index : span;
            }
            if (next == UINT64_MAX)
                found = data ? _ENXIO : size;
            else
                found = next == index ? off : (off_t_) (next * TMPFS_BLOCK);
        }
        if (found >= size)
            found = data ? _ENXIO : size;
    }
    unlock(&inode->lock);
    return found;
}

static off_t_ tmpfs_lseek(struct fd *fd, off_t_ off, int whence) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if ((whence == LSEEK_DATA || whence == LSEEK_HOLE) && S_ISREG(inode->stat.mode)) {
        off_t_ found = file_seek_data(inode, off, whence == LSEEK_DATA);
        if (found >= 0)
            fd->offset = found;
        return found;
    }
    qword_t size = 0;
    if (whence == LSEEK_END) {
        lock(&inode->lock);
        size = inode->stat.size;
        unlock(&inode->lock);
    }
    if (whence == LSEEK_SET && off < 0)
        return _EINVAL;
    int err = generic_seek(fd, off, whence, size);
    if (err < 0)
        return err;
    return fd->offset;
}

// Positions: 0 is ".", 1 is "..", and an entry with index i is at i + 2.
static int tmpfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct tmp_inode *dir = fd->tmpfs.inode;
    if (!S_ISDIR(dir->stat.mode))
        return _ENOTDIR;
    struct tmp_fs *fs = dir->fs;
    lock(&fd->lock);
    lock(&fs->lock);
    int res = 0;
    unsigned long pos = fd->offset;
    if (pos < 2) {
        struct tmp_inode *target = dir;
        if (pos == 1 && dir != fs->root) {
            struct tmp_dirent *up = inode_name(dir);
            if (up != NULL)
                target = up->dir;
        }
        entry->inode = target->stat.inode;
        entry->type = DT_DIR;
        strcpy(entry->name, pos == 0 ? "." : "..");
        fd->offset = pos + 1;
        lock(&dir->lock);
        inode_accessed_locked(dir, fd_mount(fd), fd->flags);
        unlock(&dir->lock);
        res = 1;
        goto out;
    }
    // Continue after the entry returned last when the position is still
    // just after it; otherwise (a seek, a rewind) find the position.
    struct tmp_dirent *d, *cursor = fd->tmpfs.dir_pos;
    struct list *start;
    if (cursor != NULL && cursor->index + 3 == pos)
        start = cursor->dir_link.next;
    else
        start = dir->children.next;
    struct tmp_dirent *found = NULL;
    for (struct list *it = start; it != &dir->children; it = it->next) {
        d = list_entry(it, struct tmp_dirent, dir_link);
        if (d->removed || d->index + 2 < pos)
            continue;
        found = d;
        break;
    }
    if (found == NULL)
        goto out;
    found->refcount++;
    if (cursor != NULL)
        dirent_put(cursor);
    fd->tmpfs.dir_pos = found;
    entry->inode = found->inode->stat.inode;
    entry->type = dirent_type_from_mode(found->inode->stat.mode);
    strcpy(entry->name, found->name);
    fd->offset = found->index + 3;
    res = 1;
out:
    unlock(&fs->lock);
    unlock(&fd->lock);
    return res;
}

static int tmpfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct tmp_inode *inode = fd->tmpfs.inode;
    if (!S_ISREG(inode->stat.mode))
        return _ENODEV;
    lock(&inode->lock);
    int err = 0;
    if ((flags & MMAP_SHARED) && (inode->seals & (F_SEAL_WRITE_ | F_SEAL_FUTURE_WRITE_))) {
        if (prot & P_WRITE)
            err = _EPERM;
        // Nor may mprotect make it writable later.
        prot |= P_NEVER_WRITE;
    }
    if (err == 0)
        err = file_make_host_locked(inode);
    if (err == 0 && offset >= 0)
        err = file_host_extend_locked(inode, (uint64_t) offset + ((uint64_t) pages << PAGE_BITS));
    int host_fd = inode->host_fd;
    // A memfd is charged by the page as mappings first write it.
    if (inode->touch_charge && (flags & MMAP_SHARED))
        prot |= P_FILE_TOUCH;
    unlock(&inode->lock);
    if (err < 0)
        return err;
    // The host descriptor stays open as long as the inode, and the mapping
    // holds this descriptor (do_mmap retains it), so the inode too.
    struct fd host = {.real_fd = host_fd};
    return realfs_mmap(&host, mem, start, pages, offset, prot, flags);
}

static int tmpfs_fsync(struct fd *UNUSED(fd)) {
    return 0;
}

// ======== MEMFD ========
//
// memfd_create(2): files of one tmpfs instance the app makes for them, never
// mounted and never named in a directory (nlink 0), so their pages and
// metadata are charged as every tmpfs page is (pages_charge), against the
// shared tmpfs budget and memory admission, and given back when the last
// descriptor and mapping go. ftruncate, mmap and sealing-free resizing work
// as on any tmpfs file.
static lock_t memfd_lock = LOCK_INITIALIZER;
static struct mount *memfd_mount;

static struct mount *memfd_mount_get(void) {
    lock(&memfd_lock);
    if (memfd_mount == NULL) {
        struct mount *mount = calloc(1, sizeof(struct mount));
        if (mount != NULL) {
            mount->point = strdup("");
            mount->source = strdup("memfd");
            mount->info = strdup("");
            mount->fs = &tmpfs;
            mount->id = 0xfff;
            // Held for the app's lifetime: never freed, never listed.
            mount->refcount = 1;
            if (mount->point == NULL || mount->source == NULL || mount->info == NULL ||
                    tmpfs_mount(mount) < 0) {
                free((void *) mount->point);
                free((void *) mount->source);
                free((void *) mount->info);
                free(mount);
                mount = NULL;
            }
        }
        memfd_mount = mount;
    }
    struct mount *mount = memfd_mount;
    if (mount != NULL)
        mount_retain(mount);
    unlock(&memfd_lock);
    return mount;
}

struct fd *tmpfs_memfd_create(const char *name, bool allow_sealing) {
    struct mount *mount = memfd_mount_get();
    if (mount == NULL)
        return ERR_PTR(_ENOMEM);
    struct tmp_fs *fs = tmp_fs_of(mount);
    struct fd *fd = fd_create(&tmpfs_fdops);
    if (fd == NULL) {
        mount_release(mount);
        return ERR_PTR(_ENOMEM);
    }
    // Linux names it "/memfd:NAME (deleted)" in /proc/PID/fd and maps.
    char path[MAX_NAME + 32];
    snprintf(path, sizeof(path), "/memfd:%s (deleted)", name);
    lock(&fs->lock);
    struct tmp_inode *inode = inode_new(fs, S_IFREG | 0777);
    int err = IS_ERR(inode) ? PTR_ERR(inode) : meta_charge(fs, strlen(path) + 1);
    if (err < 0) {
        if (!IS_ERR(inode))
            inode_free(inode);
        unlock(&fs->lock);
        free(fd);
        mount_release(mount);
        return ERR_PTR(err);
    }
    inode->stat.nlink = 0;
    inode->touch_charge = true;
    if (allow_sealing)
        inode->seals = 0;
    inode->deleted_path = strdup(path);
    if (inode->deleted_path == NULL)
        meta_uncharge(fs, strlen(path) + 1);
    fd->tmpfs.inode = tmp_inode_get(inode);
    fd->tmpfs.dir_pos = NULL;
    fd->tmpfs.flock = FLOCK_NONE;
    unlock(&fs->lock);
    fd->mount = mount;
    fd->type = S_IFREG;
    fd->flags = O_RDWR_;
    fd->inode = inode_get(mount, inode->stat.inode);
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    return fd;
}

struct fd *tmpfs_reopen(struct fd *old, int flags) {
    if (old->ops != &tmpfs_fdops || !S_ISREG(old->tmpfs.inode->stat.mode) || (flags & (O_PATH_ | O_DIRECTORY_)))
        return NULL;
    struct tmp_inode *inode = old->tmpfs.inode;
    bool writes = flags & (O_WRONLY_ | O_RDWR_);
    struct statbuf stat;
    stat_copy(inode, &stat);
    // One that still has a name is found by it, with the checks of any open.
    if (stat.nlink != 0)
        return NULL;
    if ((flags & O_CREAT_) && (flags & O_EXCL_))
        return ERR_PTR(_EEXIST);
    if (writes && !mount_writable(fd_mount(old)))
        return ERR_PTR(_EROFS);
    if ((flags & O_NOATIME_) && !fs_superuser() && current->fsuid != stat.uid)
        return ERR_PTR(_EPERM);
    int err = access_check(&stat, ((flags & O_WRONLY_) ? 0 : AC_R) | (writes || (flags & O_TRUNC_) ? AC_W : 0));
    if (err < 0)
        return ERR_PTR(err);
    struct fd *fd = fd_create(&tmpfs_fdops);
    if (fd == NULL)
        return ERR_PTR(_ENOMEM);
    struct tmp_fs *fs = tmp_fs_of(old->mount);
    lock(&fs->lock);
    fd->tmpfs.inode = tmp_inode_get(inode);
    fd->tmpfs.dir_pos = NULL;
    fd->tmpfs.flock = FLOCK_NONE;
    unlock(&fs->lock);
    mount_retain(old->mount);
    fd->mount = old->mount;
    if (old->bind != NULL) {
        mount_retain(old->bind);
        fd->bind = old->bind;
    }
    fd->type = S_IFREG;
    fd->flags = flags;
    inode_retain(old->inode);
    fd->inode = old->inode;
    // Counted as open for writing before anything is changed: no program is
    // started from the file from here on, and none runs from it (ETXTBSY).
    if (flags & O_TRUNC_)
        err = fd_write_hold_file(fd);
    if (err == 0)
        err = fd_hold_file(fd, flags);
    if (err == 0 && (flags & O_TRUNC_)) {
        lock(&fs->lock);
        lock(&inode->lock);
        if ((inode->seals & F_SEAL_SHRINK_) && inode->stat.size != 0)
            err = _EPERM;
        else
            err = file_resize_locked(inode, 0);
        if (err == 0)
            inode_touch_locked(inode, TOUCH_M | TOUCH_C);
        unlock(&inode->lock);
        unlock(&fs->lock);
    }
    // As in generic_openat: opened for writing by someone other than root,
    // it loses its set-user-ID and set-group-ID bits.
    if (err == 0 && writes && !fs_superuser() && setattr_chown_mode(stat.mode) != stat.mode)
        err = tmpfs_fsetattr(fd, make_kill_priv_attr());
    if (err < 0) {
        fd_close(fd);
        return ERR_PTR(err);
    }
    return fd;
}

const struct fs_ops tmpfs = {
    .name = "tmpfs", .magic = TMPFS_MAGIC,
    .mount = tmpfs_mount,
    .umount = tmpfs_umount,
    .remount = tmpfs_remount,
    .statfs = tmpfs_statfs,
    .open = tmpfs_open,
    .readlink = tmpfs_readlink,
    .link = tmpfs_link,
    .unlink = tmpfs_unlink,
    .rmdir = tmpfs_rmdir,
    .rename = tmpfs_rename,
    .rename2 = tmpfs_rename2,
    .open_nameless = tmpfs_open_nameless,
    .handle_key = tmpfs_handle_key,
    .handle_path = tmpfs_handle_path,
    .symlink = tmpfs_symlink,
    .mknod = tmpfs_mknod,
    .mkdir = tmpfs_mkdir,
    .close = tmpfs_close,
    .stat = tmpfs_stat,
    .fstat = tmpfs_fstat,
    .setattr = tmpfs_setattr,
    .fsetattr = tmpfs_fsetattr,
    .utime = tmpfs_utime,
    .futime = tmpfs_futime,
    .getxattr = tmpfs_getxattr,
    .setxattr = tmpfs_setxattr,
    .listxattr = tmpfs_listxattr,
    .removexattr = tmpfs_removexattr,
    .getpath = tmpfs_getpath,
    .flock = tmpfs_flock,
};

const struct fd_ops tmpfs_fdops = {
    .read = tmpfs_read,
    .write = tmpfs_write,
    .pread = tmpfs_pread,
    .pwrite = tmpfs_pwrite,
    .lseek = tmpfs_lseek,
    .readdir = tmpfs_readdir,
    .mmap = tmpfs_mmap,
    .charge_write = tmpfs_charge_write,
    .fallocate = tmpfs_fallocate,
    .fsync = tmpfs_fsync,
};
