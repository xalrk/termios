#ifndef FS_INODE_H
#define FS_INODE_H
#include <stdatomic.h>
#include <sys/types.h>
#include "misc.h"
#include "util/list.h"
#include "util/sync.h"
struct mount;
struct fd;

struct gone_name {
    ino_t dir;
    char name[256];
};

struct inode_data {
    unsigned refcount;
    bool orphan_pending; // protected by inodes_lock, set on namespace removal
    ino_t number;
    struct mount *mount;
    struct list chain;

    struct list posix_locks;
    cond_t posix_unlock;

    uint32_t socket_id;
    // Address spaces running this file as their program (mm->exefile),
    // protected by inodes_lock. While it is not zero, the file cannot be
    // opened for writing or truncated by name (ETXTBSY), as on Linux.
    unsigned executing;
    unsigned writers; // descriptors open for writing (fs/generic.c), same lock
    atomic_uint readers; // descriptors open for reading only
    // fcntl F_SETLEASE (fs/lock.c): how many there are, or are being taken,
    // and the list of them, under that file's lock.
    atomic_uint leased;
    struct list leases;
    // The last name taken from the file while it is open, for inotify
    // (inodes_lock).
    struct gone_name *gone;

    lock_t lock;
};

struct inode_data *inode_get(struct mount *mount, ino_t inode);
void inode_retain(struct inode_data *inode);
void inode_release(struct inode_data *inode);

// generic_open must lock out anything trying to destroy an inode between
// opening the file and acquiring a reference to its inode. For this purpose
// only, the inodes_lock and inode_get_unlocked are made available. Think
// carefully before using them for anything else.
// mount->lock nests inside this.
// To quote @dril: i despise this lock. id love nothing more than to kick it
// through the wall and shatter it into 100 deadlocks. But i need it
extern lock_t inodes_lock;
struct inode_data *inode_get_unlocked(struct mount *mount, ino_t inode);

// calls mount->fs->inode_orphaned if this inode is orphaned, while holding indoes_lock
void inode_check_orphaned(struct mount *mount, ino_t ino);
// true while something (an open file, a lock, a socket name) holds the inode
bool inode_in_use(struct mount *mount, ino_t ino);
// Notes that the file, if something holds it, was called name in dir until
// now; and what was noted last, false if nothing.
void inode_name_gone(struct mount *mount, ino_t ino, ino_t dir, const char *name);
bool inode_gone_name(struct inode_data *inode, struct gone_name *out);
// A program started from the file, or one fewer (delta +1 or -1).
void inode_executing_add(struct inode_data *inode, int delta);
// Whether a running program was started from the file (see executing).
bool inode_is_executing(struct mount *mount, ino_t ino);

// file locking stuff (maybe should go in kernel/calls.h?)

#define F_RDLCK_ 0
#define F_WRLCK_ 1
#define F_UNLCK_ 2

struct file_lock {
    off_t_ start;
    off_t_ end;
    int type;
    pid_t_ pid;
    void *owner;
    struct list locks;
};

struct flock_ {
    word_t type;
    word_t whence;
    off_t_ start;
    off_t_ len;
    pid_t_ pid;
} __attribute__((packed));
struct flock32_ {
    word_t type;
    word_t whence;
    dword_t start;
    dword_t len;
    pid_t_ pid;
} __attribute__((packed));

// With ofd, the lock belongs to the open file description (F_OFD_GETLK,
// F_OFD_SETLK, F_OFD_SETLKW) instead of the process's descriptor table.
int fcntl_getlk(struct fd *fd, struct flock_ *flock, bool ofd);
// With range, the absolute range of the request (SEEK_SET) is stored there.
int fcntl_setlk(struct fd *fd, struct flock_ *flock, bool block, bool ofd, struct flock_ *range);

// locks the inode internally
void file_lock_remove_owned_by(struct fd *fd, void *owner);
void file_lock_move_owned_by(struct fd *fd, void *owner, void *new_owner);

// Seconds the holder of a lease has to give it up (/proc/sys/fs).
extern atomic_int lease_break_time;
// fcntl F_SETLEASE and F_GETLEASE of descriptor f.
int fd_lease_set(struct fd *fd, sdword_t f, int type);
int fd_lease_get(struct fd *fd);
// The last close of an open file description ends its lease.
void fd_lease_forget(struct fd *fd);
// Someone opens the file, or truncates it: asks the holders of the leases in
// the way to give them up, and waits until they have or their time is over.
// EAGAIN if it may not wait, EINTR on a signal. The caller is counted as
// a reader or writer before, so that no new lease comes in between; no locks
// held.
int inode_lease_break(struct inode_data *inode, bool writes, bool wait);

// flock(2) for a file whose file system has no flock (fs/lock.c), and the
// release of its lock at the last close of the open file description.
int flock_emulated(struct fd *fd, int operation);
void flock_emulated_release(struct fd *fd);

#endif
