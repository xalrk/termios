#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/proc.h"
#include "kernel/pidfd.h"
#include "util/sync.h"

// pidfd_open(2): a file descriptor that refers to a process. poll() returns
// POLLIN once the process has terminated (become a zombie / been reaped).
// bun uses pidfd to reap the helper processes it spawns (e.g. the `git` it
// runs at startup); with the old ENOSYS stub it fell back to a path that
// deadlocked its worker pool under iSH.

static struct fd_ops pidfd_ops;

// Registry of live pidfds so process exit can wake any poller waiting on them.
static struct list pidfd_list = LIST_INITIALIZER(pidfd_list);
static lock_t pidfd_lock = LOCK_INITIALIZER;

int_t sys_pidfd_open(pid_t_ pid, uint_t flags) {
    STRACE("pidfd_open(%d, %#x)", pid, flags);
    // Only PIDFD_NONBLOCK (== O_NONBLOCK) is defined; iSH pidfds never block on
    // read anyway, so accept it and ignore.
    if ((flags & ~(O_NONBLOCK_)) || pid <= 0)
        return _EINVAL;

    struct fd *fd = adhoc_fd_create_named(&pidfd_ops, "[pidfd]");
    if (fd == NULL)
        return _ENOMEM;
    fd->pidfd.pid = pid;
    atomic_store_explicit(&fd->pidfd.exited, false, memory_order_relaxed);
    atomic_store_explicit(&fd->pidfd.reaped, false, memory_order_relaxed);
    fd->flags = flags;
    list_init(&fd->pidfd_links);

    // Found and registered under one hold of pids_lock, which an exit takes:
    // an exit in between would go unseen, and the descriptor would name
    // whatever process got the number next.
    lock(&pids_lock);
    struct task *task = pid_get_task_zombie(pid);
    // Linux restricts pidfd_open to thread-group leaders.
    int err = task == NULL ? _ESRCH :
        task->group == NULL || task->group->leader != task ? _EINVAL : 0;
    if (err == 0) {
        fd->pidfd.serial = pid_get(pid)->serial;
        // One that has ended and was not waited for is readable at once.
        atomic_store_explicit(&fd->pidfd.exited, task->zombie, memory_order_relaxed);
        lock(&pidfd_lock);
        list_add(&pidfd_list, &fd->pidfd_links);
        unlock(&pidfd_lock);
    }
    unlock(&pids_lock);
    if (err < 0) {
        fd_close(fd);
        return err;
    }

    // Linux always creates pidfds with O_CLOEXEC (there is no way to get a
    // non-cloexec pidfd from pidfd_open). PIDFD_NONBLOCK does not change that.
    return f_install(fd, O_CLOEXEC_);
}

static int pidfd_poll(struct fd *fd) {
    // Lock-free: read the exit flag published by pidfd_notify_exit. Must NOT
    // take pids_lock here — poll_wait() calls this with poll->lock held, and
    // the exit path takes pids_lock then wakes pidfd pollers (which grabs
    // poll->lock), so a pids_lock acquisition here would close an ABBA cycle.
    // Once it has been waited for, as on Linux, it is hung up too.
    if (atomic_load_explicit(&fd->pidfd.reaped, memory_order_acquire))
        return POLL_READ | POLL_HUP;
    return atomic_load_explicit(&fd->pidfd.exited, memory_order_acquire)
               ? POLL_READ : 0;
}

static int pidfd_close(struct fd *fd) {
    lock(&pidfd_lock);
    list_remove(&fd->pidfd_links);
    unlock(&pidfd_lock);
    return 0;
}

// Called from the exit path when `pid` has become a zombie: wake any pidfd
// poller referencing it so a blocked poll()/epoll returns POLLIN.
void pidfd_notify_exit(pid_t_ pid) {
    extern char *getenv(const char *);
    int trace = getenv("ISH_PIDFD_TRACE") ? 1 : 0;
    int matched = 0, total = 0;
    lock(&pidfd_lock);
    struct fd *fd;
    list_for_each_entry(&pidfd_list, fd, pidfd_links) {
        total++;
        if (fd->pidfd.pid == pid) {
            // Publish the exit before waking, so a poll that races the wakeup
            // still observes POLL_READ. poll_wakeup takes fd->poll_lock and
            // poll->lock but NOT pids_lock, so calling it here (under pids_lock
            // via the exit path) does not reintroduce the ABBA — pidfd_poll no
            // longer takes pids_lock.
            atomic_store_explicit(&fd->pidfd.exited, true, memory_order_release);
            poll_wakeup(fd, POLL_READ);
            matched++;
        }
    }
    unlock(&pidfd_lock);
    if (trace)
        fprintf(stderr, "[pidfd] notify_exit(pid=%d): %d/%d pidfds matched+woken\n",
                pid, matched, total);
}

// The same once it has been waited for, or needs no wait. Called with
// pids_lock held, before the number is free for another process.
void pidfd_notify_reaped(pid_t_ pid) {
    lock(&pidfd_lock);
    struct fd *fd;
    list_for_each_entry(&pidfd_list, fd, pidfd_links) {
        if (fd->pidfd.pid == pid && !atomic_load_explicit(&fd->pidfd.reaped, memory_order_relaxed)) {
            atomic_store_explicit(&fd->pidfd.exited, true, memory_order_release);
            atomic_store_explicit(&fd->pidfd.reaped, true, memory_order_release);
            poll_wakeup(fd, POLL_READ | POLL_HUP);
        }
    }
    unlock(&pidfd_lock);
}

// pidfd_send_signal(2): kill() of the process the pidfd names, or with a
// siginfo, sigqueue() of it under the rules of rt_sigqueueinfo. The number's
// serial tells whether it is still that process's: a zombie takes the call,
// as on Linux, and a later process with the same number is never signalled
// through the descriptor.
int_t sys_pidfd_send_signal(fd_t pidfd, int_t sig, addr_t info_addr, uint_t flags) {
    STRACE("pidfd_send_signal(%d, %d, %#llx, %#x)", pidfd, sig, (unsigned long long) info_addr, flags);
    // PIDFD_SIGNAL_THREAD_GROUP is what no flag means; the thread and
    // process-group targets (Linux 6.9) are not supported.
    if (flags & ~2u)
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(pidfd);
    if (fd == NULL)
        return _EBADF;
    // As on Linux, a directory /proc/PID names its process here too.
    bool by_proc = fd->ops == &procfs_fdops && fd->proc.entry.meta == &proc_pid;
    if (fd->ops != &pidfd_ops && !by_proc)
        return _EBADF;
    pid_t_ pid = by_proc ? fd->proc.entry.pid : fd->pidfd.pid;
    // A caller-made siginfo must name the signal sent, and may pass the
    // signal off as the kernel's or as kill()'s only to the caller itself
    // (Linux compares the calling thread with the pidfd's pid).
    struct siginfo_ info;
    if (info_addr != 0) {
        if (user_get(info_addr, info))
            return _EFAULT;
        if (info.sig != sig)
            return _EINVAL;
        if ((info.code >= 0 || info.code == SI_TKILL_) && pid != current->pid)
            return _EPERM;
    }
    // Checked and sent under pids_lock, under which the exit is published
    // (pidfd_notify_exit) and the pid is freed: the process cannot be reaped
    // and its number given to another between the check and the signal.
    int err;
    lock(&pids_lock);
    struct pid *slot = pid_get(pid);
    if (slot == NULL || slot->serial != (by_proc ? fd->proc.entry.pid_serial : fd->pidfd.serial)) {
        err = _ESRCH;
    } else {
        struct task *task = pid_get_task_zombie(pid);
        if (task == NULL)
            err = _ESRCH;
        else if (info_addr != 0)
            err = kill_process_info_locked(task, sig, info);
        else
            err = kill_process_locked(task, sig);
    }
    unlock(&pids_lock);
    return err;
}

pid_t_ pidfd_get_pid(fd_t f, bool *nonblock) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL || fd->ops != &pidfd_ops)
        return _EBADF;
    *nonblock = (fd->flags & O_NONBLOCK_) != 0;
    // A number another process has by now is not the one meant.
    lock(&pids_lock);
    struct pid *slot = pid_get(fd->pidfd.pid);
    bool gone = slot == NULL || slot->serial != fd->pidfd.serial;
    unlock(&pids_lock);
    return gone ? _ESRCH : fd->pidfd.pid;
}

// pidfd_getfd(2): a copy of a descriptor of another process, for whoever may
// trace it.
int_t sys_pidfd_getfd(fd_t pidfd, fd_t target, uint_t flags) {
    STRACE("pidfd_getfd(%d, %d, %#x)", pidfd, target, flags);
    if (flags != 0)
        return _EINVAL;
    struct fd *process FD_REF = f_get_retained(pidfd);
    if (process == NULL || process->ops != &pidfd_ops)
        return _EBADF;
    int err;
    struct fd *fd = task_fd_take(process->pidfd.pid, target, &process->pidfd.exited, NULL, &err);
    return fd == NULL ? err : f_install(fd, O_CLOEXEC_);
}

#define KCMP_FILE_ 0
#define KCMP_VM_ 1
#define KCMP_FILES_ 2
#define KCMP_FS_ 3
#define KCMP_SIGHAND_ 4
#define KCMP_IO_ 5
#define KCMP_SYSVSEM_ 6

// kcmp(2): whether two processes share something. 0 for the same, else 1 or
// 2, an order.
int_t sys_kcmp(pid_t_ pid1, pid_t_ pid2, int_t type, qword_t idx1, qword_t idx2) {
    STRACE("kcmp(%d, %d, %d, %llu, %llu)", pid1, pid2, type, (unsigned long long) idx1, (unsigned long long) idx2);
    uintptr_t what[2] = {0, 0};
    qword_t idx[2] = {idx1, idx2};
    struct fdtable *files[2] = {NULL, NULL};
    int err = 0;
    lock(&pids_lock);
    struct task *tasks[2] = {pid_get_task(pid1), pid_get_task(pid2)};
    if (tasks[0] == NULL || tasks[1] == NULL)
        err = _ESRCH;
    else if (!task_may_access(tasks[0]) || !task_may_access(tasks[1]))
        err = _EPERM;
    for (int i = 0; i < 2 && err == 0; i++) {
        struct task *task = tasks[i];
        switch (type) {
            case KCMP_FILE_:
                files[i] = fdtable_retain_task(task); // looked at below
                break;
            case KCMP_VM_: what[i] = (uintptr_t) task->mm; break;
            case KCMP_FILES_: what[i] = (uintptr_t) task->files; break;
            case KCMP_FS_: what[i] = (uintptr_t) task->fs; break;
            case KCMP_SIGHAND_: what[i] = (uintptr_t) task->sighand; break;
            // Neither is kept apart from what a new process has, which is
            // nothing: the same, as on Linux.
            case KCMP_IO_:
            case KCMP_SYSVSEM_: break;
            default: err = _EINVAL;
        }
    }
    unlock(&pids_lock);
    if (err == 0 && type == KCMP_FILE_) {
        struct fd *fds[2];
        for (int i = 0; i < 2; i++) {
            fds[i] = fdtable_take(files[i], idx[i] <= INT32_MAX ? (fd_t) idx[i] : -1, NULL);
            what[i] = (uintptr_t) fds[i];
            if (fds[i] == NULL)
                err = _EBADF;
        }
        for (int i = 0; i < 2; i++)
            if (fds[i] != NULL)
                fd_close(fds[i]);
    }
    if (err < 0)
        return err;
    return what[0] == what[1] ? 0 : what[0] < what[1] ? 1 : 2;
}

// process_madvise(2): advice about another process's memory. All that can be
// given is a hint, and none is needed here: the ranges are checked and
// counted.
int_t sys_process_madvise(fd_t pidfd, addr_t vec_addr, qword_t vec_len, int_t advice, uint_t flags) {
    STRACE("process_madvise(%d, %#llx, %llu, %d, %#x)", pidfd, (unsigned long long) vec_addr,
            (unsigned long long) vec_len, advice, flags);
    if (flags != 0 || vec_len > 1024)
        return _EINVAL;
    struct { uint64_t base, len; } vec[vec_len ? vec_len : 1];
    if (vec_len != 0 && user_read(vec_addr, vec, vec_len * sizeof(vec[0])))
        return _EFAULT;
    bool nonblock;
    pid_t_ pid = pidfd_get_pid(pidfd, &nonblock);
    if (pid < 0)
        return pid;
    // WILLNEED, COLD, PAGEOUT and COLLAPSE
    if (advice != 3 && advice != 20 && advice != 21 && advice != 25)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    int err = task == NULL ? _ESRCH : !task_may_access(task) ? _EPERM : 0;
    unlock(&pids_lock);
    if (err < 0)
        return err;
    uint64_t total = 0;
    for (qword_t i = 0; i < vec_len; i++) {
        if (vec[i].base & (PAGE_SIZE - 1))
            return _EINVAL;
        if (vec[i].len > INT32_MAX - total)
            return _EINVAL;
        total += vec[i].len;
    }
    return (int_t) total;
}

static struct fd_ops pidfd_ops = {
    .poll = pidfd_poll,
    .access = O_RDWR_,
    .close = pidfd_close,
};
