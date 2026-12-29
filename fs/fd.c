#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/resource.h"
#include "kernel/fs.h"
#include "fs/poll.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/pipe.h"
#include "fs/real.h"
#include "kernel/fsnotify.h"

struct fd *fd_create(const struct fd_ops *ops) {
    struct fd *fd = malloc(sizeof(struct fd));
    if (fd == NULL)
        return NULL;
    *fd = (struct fd) {};
    fd->ops = ops;
    fd->refcount = 1;
    fd->flags = 0;
    fd->mount = NULL;
    fd->offset = 0;
    list_init(&fd->poll_fds);
    list_init(&fd->pidfd_links);
    lock_init(&fd->poll_lock);
    lock_init(&fd->lock);
    cond_init(&fd->cond);
    return fd;
}

struct fd *fd_retain(struct fd *fd) {
    fd->refcount++;
    return fd;
}

int fd_close(struct fd *fd) {
    int err = 0;
    // Read first: once this reference is gone another thread may drop the last
    // one and free fd. A message that takes or gives up its hold in between
    // has a reference of its own to drop later, which looks again.
    unsigned in_messages = fd->ops == &socket_fdops ? atomic_load(&fd->scm_refs) : 0;
    unsigned left = --fd->refcount;
    // The last reference outside descriptor-passing messages is gone: the
    // socket may now be held only in a circle of messages.
    if (left != 0 && left <= in_messages)
        sock_scm_collect();
    if (left == 0) {
        if ((fd->fsnotify_flags & FSNOTIFY_FD_OPENED) && fsnotify_active())
            fsnotify_fd_event(fd, fd->flags & (O_WRONLY_ | O_RDWR_) ? IN_CLOSE_WRITE_ : IN_CLOSE_NOWRITE_);
        fd_lease_forget(fd);
        dnotify_forget(fd, NULL);
        fd_async_forget(fd);
        poll_cleanup_fd(fd);
        // The last reference to the open file description: its OFD locks go.
        if (fd->inode)
            file_lock_remove_owned_by(fd, fd);
        flock_emulated_release(fd);
        if (fd->ops->close)
            err = fd->ops->close(fd);
        // see comment in close in kernel/fs.h
        if (fd->mount && fd->mount->fs->close && fd->mount->fs->close != fd->ops->close) {
            int new_err = fd->mount->fs->close(fd);
            if (new_err < 0)
                err = new_err;
        }

        free(fd->fsnotify_cache);
        fd_mount_put(fd);
        if (fd->inode)
            inode_release(fd->inode);
        if (fd->mount)
            mount_release(fd->mount);
        free(fd);
    }
    return err;
}

static int fdtable_resize(struct fdtable *table, unsigned size);

struct fdtable *fdtable_new(int size) {
    struct fdtable *fdt = malloc(sizeof(struct fdtable));
    if (fdt == NULL)
        return ERR_PTR(_ENOMEM);
    fdt->refcount = 1;
    fdt->given_up = 0;
    fdt->size = 0;
    fdt->files = NULL;
    fdt->cloexec = NULL;
    fdt->generation = NULL;
    lock_init(&fdt->lock);
    int err = fdtable_resize(fdt, size);
    if (err < 0) {
        free(fdt);
        return ERR_PTR(err);
    }
    return fdt;
}

static int fdtable_close(struct fdtable *table, fd_t f);

// Orders the ends of references to one table: whoever leaves only given up ones
// behind closes the files. Taken for a moment, with no other lock inside.
static lock_t table_ends_lock = LOCK_INITIALIZER;

// Closes the files of a table that only given up references are left of. The
// caller has one more. A thread stuck in a close has the table locked for as
// long as that takes: its files then go when it does.
static void fdtable_close_files(struct fdtable *table) {
    for (int tries = 0; trylock(&table->lock) != 0; tries++) {
        if (tries == 100)
            return;
        const struct timespec pause = {0, 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    for (fd_t f = 0; (unsigned) f < table->size; f++)
        fdtable_close(table, f);
    unlock(&table->lock);
}

static void fdtable_free_last(struct fdtable *table) {
    lock(&table->lock);
    for (fd_t f = 0; (unsigned) f < table->size; f++)
        fdtable_close(table, f);
    free(table->files);
    free(table->cloexec);
    free(table->generation);
    unlock(&table->lock);
    pthread_mutex_destroy(&table->lock.m);
    free(table);
}

void fdtable_release(struct fdtable *table) {
    // Drop the reference before touching the lock: a non-final releaser must
    // never unlock a mutex that the final releaser can already have freed.
    lock(&table_ends_lock);
    unsigned left = atomic_fetch_sub(&table->refcount, 1) - 1;
    bool files_end = left != 0 && left == atomic_load(&table->given_up);
    if (files_end)
        atomic_fetch_add(&table->refcount, 1);
    unlock(&table_ends_lock);
    if (files_end) {
        fdtable_close_files(table);
        lock(&table_ends_lock);
        left = atomic_fetch_sub(&table->refcount, 1) - 1;
        unlock(&table_ends_lock);
    }
    if (left == 0)
        fdtable_free_last(table);
}

void fdtable_give_up(struct fdtable *table) {
    lock(&table_ends_lock);
    atomic_fetch_add(&table->given_up, 1);
    atomic_fetch_add(&table->refcount, 1); // for the release below
    unlock(&table_ends_lock);
    fdtable_release(table);
}

void fdtable_release_given_up(struct fdtable *table) {
    lock(&table_ends_lock);
    atomic_fetch_sub(&table->given_up, 1);
    unlock(&table_ends_lock);
    fdtable_release(table);
}

struct fdtable *fdtable_retain_task(struct task *task) {
    // An ending task may already have released it.
    if (task->exiting || task->files == NULL)
        return NULL;
    atomic_fetch_add(&task->files->refcount, 1);
    return task->files;
}

struct fd *fdtable_take(struct fdtable *table, fd_t f, bool *cloexec) {
    if (table == NULL)
        return NULL;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    if (fd != NULL) {
        fd_retain(fd);
        if (cloexec != NULL)
            *cloexec = bit_test(f, table->cloexec);
    }
    unlock(&table->lock);
    fdtable_release(table);
    return fd;
}

struct fd *task_fd_take(pid_t_ pid, fd_t f, atomic_bool *exited, bool *cloexec, int *err) {
    for (;;) {
        lock(&pids_lock);
        struct task *task = exited != NULL && atomic_load(exited) ? NULL : pid_get_task(pid);
        // A process whose first thread has ended lives on in the others.
        if (task != NULL && task->exiting && task->group != NULL && task_is_leader(task)) {
            struct task *thread;
            list_for_each_entry(&task->group->threads, thread, group_links) {
                if (!thread->exiting) {
                    task = thread;
                    break;
                }
            }
        }
        *err = 0;
        if (task == NULL)
            *err = _ESRCH;
        else if (!task_may_access(task))
            *err = _EPERM;
        else if (task->exiting || task->files == NULL)
            *err = _ESRCH;
        if (*err < 0) {
            unlock(&pids_lock);
            return NULL;
        }
        // Only tried: a close holds this lock and may then take pids_lock.
        struct fdtable *table = task->files;
        if (trylock(&table->lock) == 0) {
            struct fd *fd = fdtable_get(table, f);
            if (fd != NULL) {
                fd_retain(fd);
                if (cloexec != NULL)
                    *cloexec = bit_test(f, table->cloexec);
            } else {
                *err = _EBADF;
            }
            unlock(&table->lock);
            unlock(&pids_lock);
            return fd;
        }
        unlock(&pids_lock);
        const struct timespec pause = {0, 20 * 1000};
        nanosleep(&pause, NULL);
    }
}

void fdtable_move_locks(struct fdtable *from, struct fdtable *to) {
    lock(&to->lock);
    for (fd_t f = 0; (unsigned) f < to->size; f++)
        if (to->files[f] != NULL && to->files[f]->inode != NULL)
            file_lock_move_owned_by(to->files[f], from, to);
    unlock(&to->lock);
}

static int fdtable_resize(struct fdtable *table, unsigned size) {
    // currently the only legitimate use of this is to expand the table
    assert(size > table->size);

    struct fd **files = malloc(sizeof(struct fd *) * size);
    if (files == NULL)
        return _ENOMEM;
    memset(files, 0, sizeof(struct fd *) * size);
    if (table->files)
        memcpy(files, table->files, sizeof(struct fd *) * table->size);

    bits_t *cloexec = malloc(BITS_SIZE(size));
    if (cloexec == NULL) {
        free(files);
        return _ENOMEM;
    }
    memset(cloexec, 0, BITS_SIZE(size));
    if (table->cloexec)
        memcpy(cloexec, table->cloexec, BITS_SIZE(table->size));

    uint64_t *generation = calloc(size, sizeof(*generation));
    if (generation == NULL) {
        free(files);
        free(cloexec);
        return _ENOMEM;
    }
    if (table->generation)
        memcpy(generation, table->generation, sizeof(*generation) * table->size);

    // Commit all three allocations together; failures leave the table intact.
    free(table->generation);
    table->generation = generation;
    free(table->files);
    table->files = files;
    free(table->cloexec);
    table->cloexec = cloexec;
    table->size = size;
    return 0;
}

struct fdtable *fdtable_copy(struct fdtable *table) {
    lock(&table->lock);
    int size = table->size;
    struct fdtable *new_table = fdtable_new(size);
    if (IS_ERR(new_table)) {
        unlock(&table->lock);
        return new_table;
    }
    memcpy(new_table->files, table->files, sizeof(struct fd *) * size);
    for (fd_t f = 0; f < size; f++)
        if (new_table->files[f])
            new_table->files[f]->refcount++;
    memcpy(new_table->cloexec, table->cloexec, BITS_SIZE(size));
    memcpy(new_table->generation, table->generation, sizeof(*table->generation) * size);
    unlock(&table->lock);
    return new_table;
}

static int fdtable_expand(struct fdtable *table, fd_t max) {
    unsigned size = max + 1;
    if (size > rlimit(RLIMIT_NOFILE_))
        return _EMFILE;
    if (table->size >= size)
        return 0;
    return fdtable_resize(table, max + 1);
}

struct fd *fdtable_get(struct fdtable *table, fd_t f) {
    if (f < 0 || (unsigned) f >= table->size)
        return NULL;
    return table->files[f];
}

struct fd *f_get(fd_t f) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, f);
    unlock(&current->files->lock);
    return fd;
}

// Acquire while the table still owns the object; retaining after f_get races close.
struct fd *f_get_retained(fd_t f) {
    struct fdtable *table = current->files;
    if (!table)
        return NULL;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    if (fd)
        fd_retain(fd);
    unlock(&table->lock);
    return fd;
}

void f_install_release(struct fd_install_token *token) {
    struct fdtable *table = token->table;
    *token = (struct fd_install_token) {};
    if (table)
        fdtable_release(table); // Always called without the table lock.
}

bool f_uninstall(struct fd_install_token *token) {
    struct fdtable *table = token->table;
    if (!table)
        return false;
    fd_t f = token->slot;
    struct fd *expected = token->expected;
    lock(&table->lock);
    bool installed = fdtable_get(table, f) == expected &&
        table->generation[f] == token->generation;
    if (installed) {
        if (expected->inode)
            file_lock_remove_owned_by(expected, table);
        table->files[f] = NULL;
        bit_clear(f, table->cloexec);
    }
    unlock(&table->lock);
    if (installed)
        fd_close(expected);
    f_install_release(token);
    return installed;
}

// Caller holds table->lock; consumes the reference only on success.
static fd_t f_install_start(struct fdtable *table, struct fd *fd, fd_t start) {
    assert(start >= 0);
    unsigned size = rlimit(RLIMIT_NOFILE_);
    if (size > table->size)
        size = table->size;

    fd_t f;
    for (f = start; (unsigned) f < size; f++)
        if (table->files[f] == NULL)
            break;
    if ((unsigned) f >= size) {
        int err = fdtable_expand(table, f);
        if (err < 0)
            f = err;
    }

    if (f >= 0) {
        if (table->generation[f] == UINT64_MAX)
            return _EOVERFLOW;
        ++table->generation[f];
        table->files[f] = fd;
        bit_clear(f, table->cloexec);
    }
    return f;
}

int fd_check_free(void) {
    struct fdtable *table = current->files;
    rlim_t_ limit = rlimit(RLIMIT_NOFILE_);
    lock(&table->lock);
    unsigned size = limit < table->size ? limit : table->size;
    bool room = limit > table->size;
    for (unsigned f = 0; !room && f < size; f++)
        room = table->files[f] == NULL;
    unlock(&table->lock);
    return room ? 0 : _EMFILE;
}

static fd_t f_install_common(struct fd *fd, int flags, struct fd_install_token *token) {
    struct fdtable *table = current->files;
    if (token)
        *token = (struct fd_install_token) {};
    lock(&table->lock);
    fd_t f = f_install_start(table, fd, 0);
    if (f >= 0) {
        if (flags & O_CLOEXEC_)
            bit_set(f, table->cloexec);
        // Beside the flags it was opened with: O_APPEND, a pipe's O_DIRECT.
        if (flags & O_NONBLOCK_) {
            int have = fd_getflags(fd);
            fd_setflags(fd, (have > 0 ? have : 0) | O_NONBLOCK_);
        }
        if (token) {
            // Capture and pin DURING publication, before any unlock/rebind.
            table->refcount++;
            *token = (struct fd_install_token) {
                .table = table, .slot = f,
                .generation = table->generation[f], .expected = fd,
            };
        }
    }
    unlock(&table->lock);
    if (f < 0)
        fd_close(fd);
    return f;
}

fd_t f_install(struct fd *fd, int flags) {
    return f_install_common(fd, flags, NULL);
}

fd_t f_install_owned(struct fd *fd, int flags, struct fd_install_token *token) {
    assert(token);
    return f_install_common(fd, flags, token);
}

// fcntl_setlk for descriptor f. A record lock is owned by the descriptor
// table, and closing any descriptor of the file removes the table's locks:
// one granted after another thread closed f would outlive every close and
// exit. Linux takes such a lock back and fails with EBADF, and so does this.
// The check runs under the table lock, which fdtable_close holds while it
// removes locks, so a close either comes first and is seen, or comes after
// and removes the lock itself. An OFD lock belongs to the open file
// description, which this call holds a reference to: Linux keeps it, and
// the last close of the description removes it.
static int fd_setlk(fd_t f, struct fd *fd, struct flock_ *flock, bool blocking, bool ofd) {
    if (ofd && flock->pid != 0)
        return _EINVAL;
    // The range granted, as it was when the call asked for it: the offset
    // or size a SEEK_CUR or SEEK_END range depends on may change during a
    // wait, and the undo must take back exactly what was granted.
    struct flock_ undo = {0};
    int err = fcntl_setlk(fd, flock, blocking, ofd, &undo);
    if (err < 0 || flock->type == F_UNLCK_ || ofd)
        return err;
    struct fdtable *table = current->files;
    lock(&table->lock);
    bool closed = fdtable_get(table, f) != fd;
    unlock(&table->lock);
    if (closed) {
        undo.type = F_UNLCK_;
        fcntl_setlk(fd, &undo, false, false, NULL);
        return _EBADF;
    }
    return err;
}

static int fdtable_close(struct fdtable *table, fd_t f) {
    struct fd *fd = fdtable_get(table, f);
    if (fd == NULL)
        return _EBADF;
    if (fd->inode != NULL) // temporary hack for files like sockets that right now don't have inodes but will eventually
        file_lock_remove_owned_by(fd, table);
    // Asked for by a program that has now closed it, whoever else has it open.
    dnotify_forget(fd, table);
    mq_descriptor_closed(fd);
    int err = fd_close(fd);
    table->files[f] = NULL;
    bit_clear(f, table->cloexec);
    return err;
}

int f_close(fd_t f) {
    lock(&current->files->lock);
    int err = fdtable_close(current->files, f);
    unlock(&current->files->lock);
    return err;
}

dword_t sys_close(fd_t f) {
    STRACE("close(%d)", f);
    return f_close(f);
}

#define CLOSE_RANGE_UNSHARE_ (1u << 1)
#define CLOSE_RANGE_CLOEXEC_ (1u << 2)

dword_t sys_close_range(uint_t first, uint_t last, uint_t flags) {
    STRACE("close_range(%u, %u, %#x)", first, last, flags);

    if (flags & ~(CLOSE_RANGE_UNSHARE_ | CLOSE_RANGE_CLOEXEC_))
        return _EINVAL;
    if (first > last)
        return _EINVAL;
    if (flags & CLOSE_RANGE_UNSHARE_) {
        int err = exec_unshare_files_fs(false);
        if (err < 0)
            return err;
    }

    struct fdtable *table = current->files;
    lock(&table->lock);

    if (table->size == 0) {
        unlock(&table->lock);
        return 0;
    }

    uint_t capped_last = last;
    if (capped_last >= table->size)
        capped_last = table->size - 1;
    if (first >= table->size || first > capped_last) {
        unlock(&table->lock);
        return 0;
    }

    for (uint_t f = first; f <= capped_last; f++) {
        if (flags & CLOSE_RANGE_CLOEXEC_) {
            if (table->files[f] != NULL)
                bit_set(f, table->cloexec);
            continue;
        }
        if (table->files[f] != NULL)
            fdtable_close(table, (fd_t)f);
    }

    unlock(&table->lock);
    return 0;
}

void fdtable_do_cloexec(struct fdtable *table) {
    lock(&table->lock);
    for (fd_t f = 0; (unsigned) f < table->size; f++)
        if (bit_test(f, table->cloexec))
            fdtable_close(table, f);
    unlock(&table->lock);
}

#define F_DUPFD_ 0
#define F_GETFD_ 1
#define F_SETFD_ 2
#define F_GETFL_ 3
#define F_SETFL_ 4
#define F_SETOWN_ 8
#define F_GETOWN_ 9
#define F_SETOWN_EX_ 15
#define F_GETOWN_EX_ 16

#define F_GETLK_ 5
#define F_SETLK_ 6
#define F_SETLKW_ 7
#define F_GETLK64_ 12
#define F_SETLK64_ 13
#define F_SETLKW64_ 14

#define F_OFD_GETLK_ 36
#define F_OFD_SETLK_ 37
#define F_OFD_SETLKW_ 38

#define F_DUPFD_CLOEXEC_ 1030
#define F_SETSIG_ 10
#define F_GETSIG_ 11
#define F_SETPIPE_SZ_ 1031
#define F_GETPIPE_SZ_ 1032
#define F_NOTIFY_ 1026
#define F_SETLEASE_ 1024
#define F_GETLEASE_ 1025
#define F_ADD_SEALS_ 1033
#define F_GET_SEALS_ 1034

struct f_owner_ex_ {
    int_t type;
    pid_t_ pid;
};
#define F_OWNER_TID_ 0
#define F_OWNER_PID_ 1
#define F_OWNER_PGRP_ 2

// A host's pipe (a FIFO, or the app's standard input or output): Darwin gives
// one size only.
#define HOST_PIPE_SIZE 65536
static int pipe_get_size(struct fd *fd) {
    if (fd_pipe(fd) != NULL)
        return pipe_get_capacity(fd_pipe(fd));
#if defined(__linux__)
    int size = fcntl(fd->real_fd, 1032 /* F_GETPIPE_SZ */);
    return size < 0 ? errno_map() : size;
#else
    return HOST_PIPE_SIZE;
#endif
}

static int pipe_set_size(struct fd *fd, dword_t size) {
    if (fd_pipe(fd) != NULL)
        return pipe_set_capacity(fd_pipe(fd), size);
    if (size > INT_MAX)
        return _EINVAL;
    if (size > PIPE_SIZE_MAX_ || (size > (dword_t) pipe_size_max && !superuser()))
        return _EPERM;
#if defined(__linux__)
    int res = fcntl(fd->real_fd, 1031 /* F_SETPIPE_SZ */, (int) size);
    return res < 0 ? errno_map() : res;
#else
    return HOST_PIPE_SIZE;
#endif
}

static bool fd_is_pipe(struct fd *fd) {
    return fd_pipe(fd) != NULL || fd_is_host_pipe(fd);
}

#ifdef GUEST_ARM64
// struct flock as AArch64 Linux lays it out for F_GETLK, F_SETLK and
// F_SETLKW: l_start is 8-byte aligned, and the struct is padded to 32 bytes.
struct flock_arm64_ {
    word_t type;
    word_t whence;
    dword_t pad;
    sqword_t start;
    sqword_t len;
    pid_t_ pid;
    dword_t pad2;
};
_Static_assert(sizeof(struct flock_arm64_) == 32, "struct flock on AArch64");
#endif

dword_t sys_dup(fd_t f) {
    STRACE("dup(%d)", f);
    struct fd *fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return f_install(fd, 0);
}

static dword_t dup_to(fd_t f, fd_t new_f, int_t flags, bool dup2) {
    if (flags & ~O_CLOEXEC_ || (!dup2 && f == new_f))
        return _EINVAL;
    struct fdtable *table = current->files;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    int err = _EBADF;
    if (!fd)
        goto out;
    if (f == new_f) { // Linux dup2: validate source, but preserve CLOEXEC/identity.
        err = new_f;
        goto out;
    }
    if (new_f < 0 || (unsigned) new_f >= rlimit(RLIMIT_NOFILE_))
        goto out;
    err = fdtable_expand(table, new_f);
    if (err < 0)
        goto out;
    if (table->generation[new_f] == UINT64_MAX) {
        err = _EOVERFLOW;
        goto out;
    }
    fd_retain(fd);
    fdtable_close(table, new_f);
    ++table->generation[new_f];
    table->files[new_f] = fd;
    bit_clear(new_f, table->cloexec);
    if (flags & O_CLOEXEC_)
        bit_set(new_f, table->cloexec);
    err = new_f;
out:
    unlock(&table->lock);
    return err;
}

dword_t sys_dup3(fd_t f, fd_t new_f, int_t flags) {
    STRACE("dup3(%d, %d, %d)", f, new_f, flags);
    return dup_to(f, new_f, flags, false);
}

dword_t sys_dup2(fd_t f, fd_t new_f) {
    return dup_to(f, new_f, 0, true);
}

int fd_getflags(struct fd *fd) {
    // The host descriptor of an O_PATH open is an ordinary one (or, on Linux,
    // a host O_PATH one whose flags cannot be changed): report the guest's.
    if (fd->flags & O_PATH_)
        return fd->flags & ~O_CLOEXEC_;
    int async = fd->async_on ? O_ASYNC_ : 0;
    int flags = fd->flags;
    if (fd->ops->getflags) {
        flags = fd->ops->getflags(fd);
        if (flags < 0)
            return flags;
        // What only the guest's side of the open file knows.
        const int kept = O_DIRECTORY_ | O_NOFOLLOW_ | O_DIRECT_ | O_NOATIME_;
        flags = (flags & ~kept) | (fd->flags & kept);
    }
    // What was for the open itself is over.
    return fd->ops->access | (flags & ~(O_CREAT_ | O_EXCL_ | O_NOCTTY_ | O_TRUNC_ | O_CLOEXEC_)) | async;
}

#define FD_ALLOWED_FLAGS (O_APPEND_ | O_NONBLOCK_)
int fd_setflags(struct fd *fd, int flags) {
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (fd->ops->setflags)
        return fd->ops->setflags(fd, flags);
    fd->flags = (fd->flags & ~FD_ALLOWED_FLAGS) | (flags & FD_ALLOWED_FLAGS);
    return 0;
}

dword_t sys_fcntl(fd_t f, dword_t cmd, addr_t arg) {
    struct fdtable *table = current->files;
    if (cmd == F_DUPFD_ || cmd == F_DUPFD_CLOEXEC_) {
        lock(&table->lock);
        struct fd *source = fdtable_get(table, f);
        int result = _EBADF;
        if (!source)
            goto dup_out;
        if ((sdword_t) arg < 0 || arg >= rlimit(RLIMIT_NOFILE_)) {
            result = _EINVAL;
            goto dup_out;
        }
        fd_retain(source);
        result = f_install_start(table, source, arg);
        if (result >= 0 && cmd == F_DUPFD_CLOEXEC_)
            bit_set(result, table->cloexec);
        unlock(&table->lock);
        if (result < 0)
            fd_close(source);
        return result;
dup_out:
        unlock(&table->lock);
        return result;
    }
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
#ifndef GUEST_ARM64
    struct flock32_ flock32;
#endif
    struct flock_ flock;
    int err;
    switch (cmd) {
        // The table lock: a descriptor installed by another thread may grow
        // the table and free the old cloexec bits.
        case F_GETFD_:
            STRACE("fcntl(%d, F_GETFD)", f);
            lock(&table->lock);
            err = bit_test(f, table->cloexec);
            unlock(&table->lock);
            return err;
        case F_SETFD_:
            STRACE("fcntl(%d, F_SETFD, 0x%x)", f, arg);
            lock(&table->lock);
            if (arg & 1)
                bit_set(f, table->cloexec);
            else
                bit_clear(f, table->cloexec);
            unlock(&table->lock);
            return 0;

        case F_GETFL_:
            STRACE("fcntl(%d, F_GETFL)", f);
            return fd_getflags(fd);
        case F_SETFL_:
            STRACE("fcntl(%d, F_SETFL, %#x)", f, arg);
            err = fd_setflags(fd, arg);
            // Without an error on a file that cannot tell, as on Linux.
            if (err >= 0 && fd_takes_async(fd))
                err = fd_async_set(fd, f, arg & O_ASYNC_);
            return err;

        // The owner that SIGIO and SIGURG go to (fs/poll.c). An O_PATH
        // descriptor has none: EBADF, as on Linux.
        case F_GETOWN_:
            STRACE("fcntl(%d, F_GETOWN)", f);
            if (fd->flags & O_PATH_)
                return _EBADF;
            return fd_owner_get(fd).id;
        case F_SETOWN_:
            STRACE("fcntl(%d, F_SETOWN, %d)", f, (int) arg);
            if (fd->flags & O_PATH_)
                return _EBADF;
            if ((int) arg == INT_MIN)
                return _EINVAL;
            return fd_owner_set(fd, (int) arg, false, true);
        case F_SETOWN_EX_: {
            STRACE("fcntl(%d, F_SETOWN_EX)", f);
            if (fd->flags & O_PATH_)
                return _EBADF;
            struct f_owner_ex_ ex;
            if (user_get(arg, ex))
                return _EFAULT;
            if (ex.type != F_OWNER_TID_ && ex.type != F_OWNER_PID_ && ex.type != F_OWNER_PGRP_)
                return _EINVAL;
            if (ex.pid < 0)
                return _EINVAL;
            return fd_owner_set(fd, ex.type == F_OWNER_PGRP_ ? -ex.pid : ex.pid, ex.type == F_OWNER_TID_, true);
        }
        case F_GETOWN_EX_: {
            STRACE("fcntl(%d, F_GETOWN_EX)", f);
            if (fd->flags & O_PATH_)
                return _EBADF;
            struct fd_owner owner = fd_owner_get(fd);
            struct f_owner_ex_ ex = {
                .type = owner.id < 0 ? F_OWNER_PGRP_ : owner.is_thread ? F_OWNER_TID_ : F_OWNER_PID_,
                .pid = owner.id < 0 ? -owner.id : owner.id,
            };
            return user_put(arg, ex) ? _EFAULT : 0;
        }
        case F_SETSIG_:
            if (fd->flags & O_PATH_)
                return _EBADF;
            if (arg >= NUM_SIGS)
                return _EINVAL;
            fd_owner_set_signal(fd, (int) arg);
            return 0;
        case F_GETSIG_:
            return fd->flags & O_PATH_ ? _EBADF : fd_owner_get(fd).signal;

        case F_SETLEASE_:
            STRACE("fcntl(%d, F_SETLEASE, %d)", f, (int) arg);
            return fd->flags & O_PATH_ ? _EBADF : fd_lease_set(fd, f, (int) arg);
        case F_GETLEASE_:
            STRACE("fcntl(%d, F_GETLEASE)", f);
            return fd->flags & O_PATH_ ? _EBADF : fd_lease_get(fd);

        case F_NOTIFY_:
            STRACE("fcntl(%d, F_NOTIFY, %#x)", f, (dword_t) arg);
            return fd->flags & O_PATH_ ? _EBADF : dnotify_set(fd, f, (dword_t) arg);

        case F_SETPIPE_SZ_:
            STRACE("fcntl(%d, F_SETPIPE_SZ, %#x)", f, arg);
            return !fd_is_pipe(fd) ? _EBADF : arg > UINT32_MAX ? _EINVAL : pipe_set_size(fd, arg);
        case F_GETPIPE_SZ_:
            STRACE("fcntl(%d, F_GETPIPE_SZ)", f);
            return !fd_is_pipe(fd) ? _EBADF : pipe_get_size(fd);

        case F_ADD_SEALS_:
            STRACE("fcntl(%d, F_ADD_SEALS, %#x)", f, arg);
            return tmpfs_add_seals(fd, arg);
        case F_GET_SEALS_:
            STRACE("fcntl(%d, F_GET_SEALS)", f);
            return tmpfs_get_seals(fd);

#ifdef GUEST_ARM64
        case F_GETLK_:
        case F_SETLK_:
        case F_SETLKW_:
        case F_OFD_GETLK_:
        case F_OFD_SETLK_:
        case F_OFD_SETLKW_: {
            static const char *const names[] = {
                [F_GETLK_] = "F_GETLK", [F_SETLK_] = "F_SETLK", [F_SETLKW_] = "F_SETLKW",
                [F_OFD_GETLK_] = "F_OFD_GETLK", [F_OFD_SETLK_] = "F_OFD_SETLK", [F_OFD_SETLKW_] = "F_OFD_SETLKW",
            };
            STRACE("fcntl(%d, %s, %#x)", f, names[cmd], arg);
            bool ofd = cmd >= F_OFD_GETLK_;
            struct flock_arm64_ fl;
            if (user_get(arg, fl))
                return _EFAULT;
            flock.type = fl.type;
            flock.whence = fl.whence;
            flock.start = fl.start;
            flock.len = fl.len;
            flock.pid = fl.pid;
            if (cmd != F_GETLK_ && cmd != F_OFD_GETLK_)
                return fd_setlk(f, fd, &flock, cmd == F_SETLKW_ || cmd == F_OFD_SETLKW_, ofd);
            if (ofd && flock.pid != 0)
                return _EINVAL;
            err = fcntl_getlk(fd, &flock, ofd);
            if (err >= 0) {
                fl.type = flock.type;
                fl.whence = flock.whence;
                fl.start = flock.start;
                fl.len = flock.len;
                fl.pid = flock.pid;
                if (user_put(arg, fl))
                    return _EFAULT;
            }
            return err;
        }
#else
        case F_GETLK_:
            STRACE("fcntl(%d, F_GETLK, %#x)", f, arg);
            if (user_read(arg, &flock32, sizeof(flock32)))
                return _EFAULT;
            flock.type = flock32.type;
            flock.whence = flock32.whence;
            flock.start = flock32.start;
            flock.len = flock32.len;
            flock.pid = flock32.pid;
            err = fcntl_getlk(fd, &flock, false);
            if (err >= 0) {
                flock32.type = flock.type;
                flock32.whence = flock.whence;
                flock32.start = flock.start;
                flock32.len = flock.len;
                flock32.pid = flock.pid;
                if (user_write(arg, &flock32, sizeof(flock32)))
                    return _EFAULT;
            }
            return err;

        case F_SETLK_:
        case F_SETLKW_:
            STRACE("fcntl(%d, F_SETLK%*s, %#x)", f, cmd == F_SETLKW_, "W", arg);
            if (user_read(arg, &flock32, sizeof(flock32)))
                return _EFAULT;
            flock.type = flock32.type;
            flock.whence = flock32.whence;
            flock.start = flock32.start;
            flock.len = flock32.len;
            flock.pid = flock32.pid;
            return fd_setlk(f, fd, &flock, cmd == F_SETLKW_, false);
#endif

#ifndef GUEST_ARM64
        // 32-bit guests pass struct flock64 to the OFD commands.
        case F_OFD_GETLK_:
#endif
        case F_GETLK64_:
            STRACE("fcntl(%d, F_GETLK64, %#x)", f, arg);
            if (user_read(arg, &flock, sizeof(flock)))
                return _EFAULT;
            if (cmd == F_OFD_GETLK_ && flock.pid != 0)
                return _EINVAL;
            err = fcntl_getlk(fd, &flock, cmd == F_OFD_GETLK_);
            if (err >= 0)
                if (user_write(arg, &flock, sizeof(flock)))
                    return _EFAULT;
            return err;

#ifndef GUEST_ARM64
        case F_OFD_SETLK_:
        case F_OFD_SETLKW_:
#endif
        case F_SETLK64_:
        case F_SETLKW64_:
            STRACE("fcntl(%d, F_SETLK%*s64, %#x)", f, cmd == F_SETLKW64_, "W", arg);
            if (user_read(arg, &flock, sizeof(flock)))
                return _EFAULT;
            return fd_setlk(f, fd, &flock, cmd == F_SETLKW64_ || cmd == F_OFD_SETLKW_,
                cmd == F_OFD_SETLK_ || cmd == F_OFD_SETLKW_);

        default:
            STRACE("fcntl(%d, %d)", f, cmd);
            return _EINVAL;
    }
}

dword_t sys_fcntl32(fd_t fd, dword_t cmd, addr_t arg) {
    switch (cmd) {
        case F_GETLK64_:
        case F_SETLK64_:
        case F_SETLKW64_:
            return _EINVAL;
    }
    return sys_fcntl(fd, cmd, arg);
}
