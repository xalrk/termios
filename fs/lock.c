#include <limits.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/inode.h"
#include "fs/pipe.h"
#include "fs/poll.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "util/timer.h"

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

// --- leases (fcntl F_SETLEASE) ---
//
// The holder of a lease is told before someone else opens the file in a way
// that is at odds with it: a read lease goes when the file is opened for
// writing or truncated, a write lease when it is opened at all. The one who
// opens waits until the holder has given the lease up, or made it a read
// lease for a reader, and at most lease_break_time seconds: then it is taken.
//
// Lock order: leases_lock before inodes_lock, and before those of fs/poll.c
// and of signals.

atomic_int lease_break_time = 45;

struct lease {
    struct fd *fd; // whose lease field this is
    struct inode_data *inode;
    sdword_t number; // the descriptor its signal names
    int type;
    // Asked to go, or to become a read lease, and by when.
    bool leaves, lowers;
    struct timespec leaves_by, lowers_by;
    struct list link;
};

static lock_t leases_lock = LOCK_INITIALIZER;
static cond_t leases_changed = COND_INITIALIZER;

// What the lease is once its holder has done what was asked.
static int lease_target(struct lease *lease) {
    return lease->leaves ? F_UNLCK_ : lease->lowers ? F_RDLCK_ : lease->type;
}

// leases_lock held. F_UNLCK frees the lease.
static void lease_change(struct lease *lease, int type) {
    if (type == F_UNLCK_) {
        list_remove(&lease->link);
        atomic_fetch_sub(&lease->inode->leased, 1);
        // The owner and the signal were the lease's, as on Linux.
        fd_owner_set(lease->fd, 0, false, true);
        fd_owner_set_signal(lease->fd, 0);
        // Last: a close that finds none does not wait for this.
        atomic_store(&lease->fd->lease, NULL);
        free(lease);
    } else {
        lease->type = type;
        if (type == F_RDLCK_)
            lease->lowers = false;
    }
    notify(&leases_changed);
}

static struct timespec lease_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now;
}

// Whether the time is over. A deadline of 0 is none.
static bool lease_over(struct timespec by, struct timespec now) {
    return by.tv_sec != 0 && !timespec_positive(timespec_subtract(by, now));
}

// Takes the leases whose holders let their time go by. leases_lock held.
static void leases_time_out(struct inode_data *inode) {
    struct timespec now = lease_now();
    struct lease *lease, *tmp;
    list_for_each_entry_safe(&inode->leases, lease, tmp, link) {
        if (lease->lowers && lease_over(lease->lowers_by, now))
            lease_change(lease, F_RDLCK_);
        if (lease->leaves && lease_over(lease->leaves_by, now))
            lease_change(lease, F_UNLCK_);
    }
}

int inode_lease_break(struct inode_data *inode, bool writes, bool wait) {
    if (atomic_load(&inode->leased) == 0)
        return 0;
    int err = 0;
    lock(&leases_lock);
    leases_time_out(inode);
    int seconds = atomic_load(&lease_break_time);
    struct timespec by = {0, 0};
    if (seconds > 0) {
        by = lease_now();
        by.tv_sec += seconds;
    }
    struct lease *lease;
    list_for_each_entry(&inode->leases, lease, link) {
        if (!writes && lease->type != F_WRLCK_)
            continue;
        if (lease->leaves || (!writes && lease->lowers))
            continue;
        if (writes) {
            lease->leaves = true;
            lease->leaves_by = by;
        } else {
            lease->lowers = true;
            lease->lowers_by = by;
        }
        struct fd_owner owner = fd_owner_get(lease->fd);
        if (owner.id != 0)
            send_io_signal(&owner, lease->number, IO_MSG_);
    }
    // The app itself opens the file: nothing of its own may stand still.
    while (current != NULL) {
        leases_time_out(inode);
        struct timespec *until = NULL;
        bool blocked = false;
        list_for_each_entry(&inode->leases, lease, link) {
            if (writes || lease->type == F_WRLCK_) {
                blocked = true;
                until = lease->leaves ? &lease->leaves_by : &lease->lowers_by;
                break;
            }
        }
        if (!blocked)
            break;
        if (!wait) {
            err = _EAGAIN;
            break;
        }
        struct timespec left = {0, 0};
        if (until->tv_sec != 0)
            left = timespec_subtract(*until, lease_now());
        if (until->tv_sec != 0 && !timespec_positive(left))
            continue;
        err = wait_for(&leases_changed, &leases_lock, until->tv_sec != 0 ? &left : NULL);
        if (err == _EINTR)
            break;
        err = 0;
    }
    unlock(&leases_lock);
    return err;
}

int fd_lease_set(struct fd *fd, sdword_t f, int type) {
    if (type == F_UNLCK_) {
        lock(&leases_lock);
        int err = fd->lease != NULL ? 0 : _EAGAIN;
        if (err == 0)
            lease_change(fd->lease, F_UNLCK_);
        unlock(&leases_lock);
        return err;
    }
    if (type != F_RDLCK_ && type != F_WRLCK_)
        return _EINVAL;
    if (fd->mount == NULL || fd->mount->fs->fstat == NULL)
        return _EINVAL;
    struct statbuf stat;
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
    if (current->fsuid != stat.uid && !(task_cap_effective(current) >> CAP_LEASE_ & 1))
        return _EACCES;
    // Where it is not known who has the file open (a folder of the device,
    // which its other apps write too), there are no leases.
    struct inode_data *inode = fd->inode;
    if (!S_ISREG(fd->type) || inode == NULL || (!fd->reads_inode && !fd->writes_inode))
        return _EINVAL;
    struct lease *made = calloc(1, sizeof(*made));
    if (made == NULL)
        return _ENOMEM;

    lock(&leases_lock);
    // Before the look at who has the file open: one who opens it after that
    // sees this count, and then waits for this lock.
    atomic_fetch_add(&inode->leased, 1);
    leases_time_out(inode);
    lock(&inodes_lock);
    unsigned writers = inode->writers, executing = inode->executing;
    unlock(&inodes_lock);
    unsigned readers = atomic_load(&inode->readers);
    err = 0;
    if (type == F_RDLCK_ ? writers != 0 : writers != fd->writes_inode || readers != fd->reads_inode || executing != 0)
        err = _EAGAIN;
    struct lease *other;
    list_for_each_entry(&inode->leases, other, link) {
        if (other->fd != fd && (type == F_WRLCK_ || other->leaves))
            err = _EAGAIN;
    }
    if (err == 0) {
        fd_owner_set(fd, current->tgid, false, false);
        if (fd->lease != NULL) {
            fd->lease->number = f;
            lease_change(fd->lease, type);
        } else {
            made->fd = fd;
            made->inode = inode;
            made->number = f;
            made->type = type;
            list_add_tail(&inode->leases, &made->link);
            fd->lease = made;
            made = NULL;
        }
    }
    if (made != NULL)
        atomic_fetch_sub(&inode->leased, 1);
    unlock(&leases_lock);
    free(made);
    return err;
}

int fd_lease_get(struct fd *fd) {
    lock(&leases_lock);
    if (fd->lease != NULL)
        leases_time_out(fd->inode);
    int type = fd->lease != NULL ? lease_target(fd->lease) : F_UNLCK_;
    unlock(&leases_lock);
    return type;
}

void fd_lease_forget(struct fd *fd) {
    if (atomic_load(&fd->lease) == NULL)
        return;
    lock(&leases_lock);
    if (fd->lease != NULL)
        lease_change(fd->lease, F_UNLCK_);
    unlock(&leases_lock);
}
