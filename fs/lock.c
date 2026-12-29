#include <limits.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/inode.h"
#include "fs/pipe.h"

static bool file_locks_overlap(struct file_lock *a, struct file_lock *b) {
    return a->end >= b->start && b->end >= a->start;
}

static bool file_locks_conflict(struct file_lock *a, struct file_lock *b) {
    if (a->owner == b->owner)
        return false;
    if (!file_locks_overlap(a, b))
        return false;
    // write locks are incompatible with other types of locks
    if (a->type == F_WRLCK_ || b->type == F_WRLCK_)
        return true;
    return false;
}

static bool file_locks_adjacent(struct file_lock *a, struct file_lock *b) {
    return a->end == b->start - 1 || b->end == a->start - 1;
}

static struct file_lock *file_lock_test(struct inode_data *inode, struct file_lock *request) {
    struct file_lock *lock;
    list_for_each_entry(&inode->posix_locks, lock, locks) {
        if (file_locks_conflict(lock, request))
            return lock;
    }
    return NULL;
}

static struct file_lock *file_lock_copy(struct file_lock *request) {
    struct file_lock *lock = malloc(sizeof(struct file_lock));
    lock->start = request->start;
    lock->end = request->end;
    lock->type = request->type;
    lock->owner = request->owner;
    lock->pid = request->pid;
    list_init(&lock->locks);
    return lock;
}

static void file_lock_delete(struct file_lock *lock) {
    list_remove(&lock->locks);
    free(lock);
}

// Deadlock detection for F_SETLKW, as Linux's posix_locks_deadlock: every
// POSIX lock owner (a descriptor table) waiting for a lock is listed with the
// owner of a lock in its way. A request whose blocker waits, directly or
// through such a chain of at most 10 owners, for the requester fails with
// EDEADLK instead of waiting. OFD locks take no part, as on Linux: their
// owners are never listed, so a chain through one ends there.
struct lock_waiter {
    void *owner;
    void *blocker; // NULL once a lock on the inode went away, until rechecked
    struct inode_data *inode;
    struct list link;
    bool listed;
};
static lock_t lock_waiters_lock = LOCK_INITIALIZER;
static struct list lock_waiters = LIST_INITIALIZER(lock_waiters);
#define MAX_DEADLK_ITERATIONS 10

// Lists me (once) as waiting for blocker, unless that would close a circle.
static bool lock_wait_deadlocks(struct lock_waiter *me, void *blocker) {
    lock(&lock_waiters_lock);
    bool deadlock = false;
    void *owner = blocker;
    for (int i = 0; i <= MAX_DEADLK_ITERATIONS; i++) {
        struct lock_waiter *waiter, *found = NULL;
        list_for_each_entry(&lock_waiters, waiter, link) {
            if (waiter->owner == owner && waiter != me) {
                found = waiter;
                break;
            }
        }
        if (found == NULL || found->blocker == NULL)
            break;
        owner = found->blocker;
        if (owner == me->owner) {
            deadlock = true;
            break;
        }
    }
    if (!deadlock) {
        me->blocker = blocker;
        if (!me->listed)
            list_add(&lock_waiters, &me->link);
        me->listed = true;
    }
    unlock(&lock_waiters_lock);
    return deadlock;
}

static void lock_wait_done(struct lock_waiter *me) {
    if (!me->listed)
        return;
    lock(&lock_waiters_lock);
    list_remove(&me->link);
    unlock(&lock_waiters_lock);
}

// Locks on the inode went away: its waiters wait for no one until each
// looks again, as Linux takes woken waiters off its list.
static void posix_unlock_notify(struct inode_data *inode) {
    notify(&inode->posix_unlock);
    lock(&lock_waiters_lock);
    struct lock_waiter *waiter;
    list_for_each_entry(&lock_waiters, waiter, link) {
        if (waiter->inode == inode)
            waiter->blocker = NULL;
    }
    unlock(&lock_waiters_lock);
}

static int file_lock_acquire(struct inode_data *inode, struct file_lock *request) {
    struct file_lock *lock;

    if (request->type != F_UNLCK_) {
        list_for_each_entry(&inode->posix_locks, lock, locks) {
            if (file_locks_conflict(lock, request))
                return _EAGAIN;
        }
    }

    // If the loop above succeeded, the lock can be placed. Now we just need to
    // add it into our existing set of locks. This is complicated because it
    // might need to:
    // - merge with an adjacent or overlapping lock of the same type
    // - override an existing overlapping lock of a different type
    // - split an existing lock into two, if it overlaps just the middle
    // - do any or all of the above at the same time

    bool found_our_locks = false;
    struct file_lock *tmp;
    list_for_each_entry_safe(&inode->posix_locks, lock, tmp, locks) {
        // To speed up looping over all of our locks, the locks are grouped by owner.
        if (!found_our_locks) {
            if (lock->owner != request->owner)
                continue;
            found_our_locks = true;
        } else {
            if (lock->owner != request->owner)
                break;
        }
        assert(lock->owner == request->owner);

        if (request->type == lock->type) {
            if (!file_locks_overlap(lock, request) && !file_locks_adjacent(request, lock))
                continue;
            // merge request with lock
            // extend request until it covers lock, then delete lock
            if (lock->start < request->start)
                request->start = lock->start;
            if (lock->end > request->end)
                request->end = lock->end;
            file_lock_delete(lock);
        } else {
            if (!file_locks_overlap(lock, request))
                continue;
            // request must subtract from the lock
            // the main thing to worry about here is if the lock is larger than
            // the request on both ends, in which case it needs to be split
            // into two locks
            //
            // test cases to think about: request on the top, lock on the bottom
            // ..::'' ''::.. ..::.. ''::'' :::... ...::: '''::: :::''' ::::::

            // every case here has the possibility of reducing the locking on some region
            posix_unlock_notify(inode);

            if (request->start > lock->start && request->end < lock->end) {
                // lock sticks out on both ends, split
                struct file_lock *lock2 = file_lock_copy(lock);
                // see below for why these can't overflow
                lock->end = request->start - 1;
                lock2->start = request->end + 1;
                list_add_after(&lock->locks, &lock2->locks);
            } else if (request->start <= lock->start && request->end >= lock->end) {
                // lock doesn't stick out at all, so just remove it
                file_lock_delete(lock);
            } else if (lock->start < request->start) {
                // lock sticks out on the start, so move the end down
                assert(lock->end >= request->start);
                // subtract can't overflow since the comparison above would fail if request->start is 0
                lock->end = request->start - 1;
            } else if (lock->end > request->end) {
                // lock sticks out on the end, so move the start up
                assert(lock->start <= request->end);
                // add can't overflow since the comparison above would fail if request->start is OFF_T_MAX
                lock->start = request->end + 1;
            }
        }
    }

    if (request->type != F_UNLCK_) {
        struct file_lock *new_lock = file_lock_copy(request);
        // Among the locks of its owner, by start: F_GETLK reports the first
        // lock in the way.
        struct list *before = &inode->posix_locks;
        bool ours = false;
        list_for_each_entry(&inode->posix_locks, lock, locks) {
            if (lock->owner != request->owner) {
                if (!ours)
                    continue;
                before = &lock->locks;
                break;
            }
            ours = true;
            if (lock->start > request->start) {
                before = &lock->locks;
                break;
            }
        }
        list_add_before(before, &new_lock->locks);
    }
    return 0;
}

#define OFF_T_MAX ~(1l << (sizeof(off_t) * 8 - 1))

static int file_lock_from_flock(struct fd *fd, struct flock_ *flock, struct file_lock *lock, bool ofd) {
    off_t_ offset;
    switch (flock->whence) {
        case LSEEK_SET:
            offset = 0;
            break;
        case LSEEK_CUR:
            if (!fd->ops->lseek) {
                offset = 0;
            } else {
                lock(&fd->lock);
                offset = fd->ops->lseek(fd, 0, LSEEK_CUR);
                unlock(&fd->lock);
                if (offset < 0)
                    return offset;
            }
            break;
        case LSEEK_END: {
            struct statbuf stat;
            int err = fd->mount->fs->fstat(fd, &stat);
            if (err < 0)
                return err;
            offset = stat.size;
            break;
        }
        default:
            return _EINVAL;
    }

    if (__builtin_add_overflow(flock->start, offset, &lock->start))
        return _EOVERFLOW;
    if (lock->start < 0)
        return _EINVAL;
    if (flock->len > 0) {
        if (__builtin_add_overflow(lock->start, flock->len - 1, &lock->end))
            return _EOVERFLOW;
    } else if (flock->len < 0) {
        lock->end = lock->start - 1;
        if (__builtin_add_overflow(lock->start, flock->len, &lock->start) || lock->start < 0)
            return _EINVAL;
    } else {
        lock->end = OFF_T_MAX;
    }
    lock->type = flock->type;
    // An open file description lock belongs to the struct fd, shared by dup
    // and fork; F_GETLK reports -1 as its process, as Linux does.
    if (ofd) {
        lock->owner = fd;
        lock->pid = -1;
    } else {
        lock->owner = current->files;
        lock->pid = current->tgid; // F_GETLK reports the process, not the thread
    }
    return 0;
}

static int flock_from_file_lock(struct file_lock *lock, struct flock_ *flock) {
    flock->type = lock->type;
    flock->whence = LSEEK_SET;
    flock->start = lock->start;
    if (lock->end != OFF_T_MAX)
        flock->len = lock->end - lock->start + 1;
    else
        flock->len = 0;
    flock->pid = lock->pid;
    return 0;
}

// Descriptors ish makes without a filesystem inode -- the terminal of a
// session, pipes, sockets -- have fd->inode == NULL. Nothing else can hold a
// record lock on them through an inode, so a lock is always granted and
// F_GETLK always finds none. (Dereferencing the NULL inode crashed the whole
// app: sudo locks its terminal with F_SETLKW.)
int fcntl_getlk(struct fd *fd, struct flock_ *flock, bool ofd) {
    if (flock->type != F_RDLCK_ && flock->type != F_WRLCK_)
        return _EINVAL;
    if (flock->whence != LSEEK_SET && flock->whence != LSEEK_CUR && flock->whence != LSEEK_END)
        return _EINVAL;
    struct inode_data *inode = fd->inode;
    if (inode == NULL) {
        flock->type = F_UNLCK_;
        return 0;
    }
    lock(&inode->lock);

    struct file_lock request;
    int err = file_lock_from_flock(fd, flock, &request, ofd);
    if (err < 0)
        goto out;
    struct file_lock *lock = file_lock_test(inode, &request);
    err = 0;
    if (lock != NULL)
        err = flock_from_file_lock(lock, flock);
    else
        flock->type = F_UNLCK_;
out:
    unlock(&inode->lock);
    return err;
}

int fcntl_setlk(struct fd *fd, struct flock_ *flock, bool blocking, bool ofd, struct flock_ *range) {
    if (flock->type != F_RDLCK_ && flock->type != F_WRLCK_ && flock->type != F_UNLCK_)
        return _EINVAL;
    int fd_mode = fd_getflags(fd) & O_ACCMODE_;
    if (flock->type == F_RDLCK_ && fd_mode == O_WRONLY_)
        return _EBADF;
    if (flock->type == F_WRLCK_ && fd_mode == O_RDONLY_)
        return _EBADF;
    if (flock->whence != LSEEK_SET && flock->whence != LSEEK_CUR && flock->whence != LSEEK_END)
        return _EINVAL;

    struct inode_data *inode = fd->inode;
    if (inode == NULL)
        return 0;   // see fcntl_getlk
    lock(&inode->lock);

    struct file_lock request;
    int err = file_lock_from_flock(fd, flock, &request, ofd);
    if (err < 0)
        goto out;
    // The range as it stands now: a SEEK_CUR or SEEK_END range read again
    // later could name other bytes (file_lock_acquire also widens request
    // when it merges).
    if (range != NULL)
        flock_from_file_lock(&request, range);
    struct lock_waiter me = {.owner = request.owner, .inode = inode};
    while ((err = file_lock_acquire(inode, &request)) == _EAGAIN) {
        if (!blocking)
            break;
        struct file_lock *blocker = file_lock_test(inode, &request);
        if (!ofd && blocker != NULL && lock_wait_deadlocks(&me, blocker->owner)) {
            err = _EDEADLK;
            break;
        }
        err = wait_for(&inode->posix_unlock, &inode->lock, NULL);
        if (err < 0)
            break;
    }
    lock_wait_done(&me);
out:
    unlock(&inode->lock);
    return err;
}

void file_lock_move_owned_by(struct fd *fd, void *owner, void *new_owner) {
    struct inode_data *inode = fd->inode;
    lock(&inode->lock);
    struct file_lock *lock;
    list_for_each_entry(&inode->posix_locks, lock, locks) {
        if (lock->owner == owner)
            lock->owner = new_owner;
    }
    unlock(&inode->lock);
}

void file_lock_remove_owned_by(struct fd *fd, void *owner) {
    struct inode_data *inode = fd->inode;
    if (inode == NULL)
        return;
    lock(&inode->lock);
    bool removed = false;
    struct file_lock *lock, *tmp;
    list_for_each_entry_safe(&inode->posix_locks, lock, tmp, locks) {
        if (lock->owner == owner) {
            file_lock_delete(lock);
            removed = true;
        }
    }
    // F_SETLKW waiters: the locks of a process that closed the file or exited
    // are gone.
    if (removed)
        posix_unlock_notify(inode);
    unlock(&inode->lock);
}

// --- flock(2) where the file system has none ---
//
// Linux allows flock on any open file. Pipes, sockets, /proc files, device
// nodes and the like get an advisory lock kept here, with the semantics of
// tmpfs's: the lock belongs to the open file description (shared by dup and
// fork, released by its last close), a conflicting request waits or fails
// with EWOULDBLOCK, and a signal ends the wait with EINTR. Locks conflict
// when their files are the same: the same inode for a file opened by path,
// the same host pipe for the two ends of a pipe, else the same open file
// description (a socket, or an epoll, event or timer descriptor).
struct emul_flock_key {
    const void *object;
    uint64_t dev, ino;
};

struct emul_flock {
    struct emul_flock_key key;
    unsigned shared;
    bool exclusive;
    unsigned users; // descriptions holding it or waiting for it
    cond_t released;
    struct list link;
};

static lock_t emul_flocks_lock = LOCK_INITIALIZER;
static struct list emul_flocks = LIST_INITIALIZER(emul_flocks);

static struct emul_flock_key emul_flock_key(struct fd *fd) {
    struct emul_flock_key key = {0};
    struct stat host;
    if (fd->inode != NULL)
        key.object = fd->inode;
    else if (fd_pipe(fd) != NULL)
        key.object = fd_pipe(fd);
    else if (S_ISFIFO(fd->stat.mode) && fd->real_fd >= 0 && fstat(fd->real_fd, &host) == 0)
        key.dev = host.st_dev, key.ino = host.st_ino;
    else
        key.object = fd;
    return key;
}

static struct emul_flock *emul_flock_get(struct emul_flock_key key) {
    struct emul_flock *entry;
    list_for_each_entry(&emul_flocks, entry, link) {
        if (entry->key.object == key.object && entry->key.dev == key.dev && entry->key.ino == key.ino) {
            entry->users++;
            return entry;
        }
    }
    entry = calloc(1, sizeof(*entry));
    if (entry == NULL)
        return NULL;
    entry->key = key;
    entry->users = 1;
    cond_init(&entry->released);
    list_add(&emul_flocks, &entry->link);
    return entry;
}

static void emul_flock_put(struct emul_flock *entry) {
    if (--entry->users > 0)
        return;
    list_remove(&entry->link);
    cond_destroy(&entry->released);
    free(entry);
}

// Drops the lock fd holds, if any. Holds emul_flocks_lock.
static void emul_flock_drop(struct fd *fd) {
    struct emul_flock *entry = fd->emul_flock;
    if (entry == NULL)
        return;
    if (fd->emul_flock_exclusive)
        entry->exclusive = false;
    else
        entry->shared--;
    fd->emul_flock = NULL;
    fd->emul_flock_exclusive = false;
    notify(&entry->released);
    emul_flock_put(entry);
}

int flock_emulated(struct fd *fd, int operation) {
    int want = operation & ~LOCK_NB_;
    if (want != LOCK_SH_ && want != LOCK_EX_ && want != LOCK_UN_)
        return _EINVAL;
    lock(&emul_flocks_lock);
    if (want == LOCK_UN_) {
        emul_flock_drop(fd);
        unlock(&emul_flocks_lock);
        return 0;
    }
    bool exclusive = want == LOCK_EX_;
    if (fd->emul_flock != NULL && fd->emul_flock_exclusive == exclusive) {
        unlock(&emul_flocks_lock);
        return 0;
    }
    struct emul_flock *entry = emul_flock_get(emul_flock_key(fd));
    if (entry == NULL) {
        unlock(&emul_flocks_lock);
        return _ENOMEM;
    }
    int err = 0;
    for (;;) {
        // Converting drops the old lock first, as Linux does; this also
        // converts one another thread took on the description meanwhile.
        emul_flock_drop(fd);
        if (!entry->exclusive && !(exclusive && entry->shared > 0))
            break;
        if (operation & LOCK_NB_) {
            err = _EAGAIN; // EWOULDBLOCK
            break;
        }
        err = wait_for(&entry->released, &emul_flocks_lock, NULL);
        if (err < 0)
            break;
    }
    if (err == 0) {
        if (exclusive)
            entry->exclusive = true;
        else
            entry->shared++;
        fd->emul_flock = entry;
        fd->emul_flock_exclusive = exclusive;
    } else {
        emul_flock_put(entry);
    }
    unlock(&emul_flocks_lock);
    return err;
}

void flock_emulated_release(struct fd *fd) {
    if (fd->emul_flock == NULL)
        return;
    lock(&emul_flocks_lock);
    emul_flock_drop(fd);
    unlock(&emul_flocks_lock);
}
