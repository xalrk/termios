#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "kernel/calls.h"
#include "kernel/ipc.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/time.h"
#include "platform/platform.h"
#include "util/sync.h"
#include "util/timer.h"
#include "fs/poll.h"

#define IPC_PRIVATE_ 0
#define IPC_CREAT_ 01000
#define IPC_EXCL_ 02000
#define IPC_RMID_ 0
#define IPC_SET_ 1
#define IPC_STAT_ 2
#define IPC_INFO_ 3
#define IPC_NOWAIT_ 04000

#define MSG_NOERROR_ 010000
#define MSG_EXCEPT_ 020000
#define MSG_COPY_ 040000
#define MSG_STAT_ 11
#define MSG_INFO_ 12
#define MSG_STAT_ANY_ 13

#define SHM_RDONLY_ 010000
#define SHM_RND_ 020000
#define SHM_REMAP_ 040000
#define SHM_EXEC_ 0100000
#define SHM_HUGETLB_ 04000
#define SHM_LOCK_ 11
#define SHM_UNLOCK_ 12
#define SHM_STAT_ 13
#define SHM_INFO_ 14
#define SHM_STAT_ANY_ 15
#define SHM_DEST_ 01000 // in the mode: removed, goes with the last attachment
#define SHM_LOCKED_ 02000
#define MMAP_MIN_PAGE 16 // /proc/sys/vm/mmap_min_addr

#define GETPID_ 11
#define GETVAL_ 12
#define GETALL_ 13
#define GETNCNT_ 14
#define GETZCNT_ 15
#define SETVAL_ 16
#define SETALL_ 17
#define SEM_STAT_ 18
#define SEM_INFO_ 19
#define SEM_STAT_ANY_ 20

#define SEM_UNDO_ 010000

struct guest_ipc_perm {
    int32_t key;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint32_t mode;
    int32_t seq;
    int64_t pad1;
    int64_t pad2;
};

_Atomic int mq_msg_default = 10, mq_msg_max = 10, mq_msgsize_default = 8192, mq_msgsize_max = 8192, mq_queues_max = 256;
static int mq_queue_count; // shm_lock
#define MQ_PRIO_MAX_ 32768

struct semop_ {
    unsigned short num;
    short op;
    short flags;
};

#define NOTIFY_COOKIE_LEN_ 32
#define NOTIFY_WOKENUP_ 1
#define NOTIFY_REMOVED_ 2

struct mq_message {
    uint_t prio;
    size_t size;
    char *data;
    struct mq_message *next;
};

// A descriptor open on a queue, woken when the queue's readiness changes.
struct mq_watch {
    struct fd *fd;
    struct mq_watch *next;
};

struct mq_queue {
    struct mq_watch *watchers; // shm_lock
    char name[256];
    int unlinked;
    int open_count;
    uid_t_ uid, gid;
    mode_t_ mode;
    // mq_notify: whom to tell of a message arriving in the empty queue.
    // The process and the program it ran then: it may start another, with
    // other ids, which has not asked.
    struct tgroup *notify_group;
    pid_t_ notify_pid;
    unsigned notify_exec_count;
    // SIGEV_THREAD: the C library's netlink socket (a host descriptor), and
    // the 32 bytes to send there.
    int notify_socket;
    char notify_cookie[NOTIFY_COOKIE_LEN_];
    struct sigevent_ notify_event;
    int64_t maxmsg;
    int64_t msgsize;
    int64_t curmsgs;
    int receivers; // waiting for a message
    struct mq_message *messages;
    struct mq_queue *next;
};

struct mq_attr_ {
    int64_t flags;
    int64_t maxmsg;
    int64_t msgsize;
    int64_t curmsgs;
    int64_t reserved[4];
};

static ssize_t mqfd_read(struct fd *fd, void *buf, size_t bufsize);
static ssize_t mqfd_write(struct fd *fd, const void *buf, size_t bufsize);
static int mqfd_close(struct fd *fd);
// Readable with a message queued, writable with room for one, as on Linux.
// Called under the poll lock, so the count is read without shm_lock; every
// change of the count wakes the queue's descriptors (mq_wake_locked).
static int mqfd_poll(struct fd *fd) {
    struct mq_queue *queue = fd->data;
    if (queue == NULL)
        return 0;
    int64_t count = __atomic_load_n(&queue->curmsgs, __ATOMIC_RELAXED);
    int types = 0;
    if (count > 0)
        types |= POLL_READ;
    if (count < queue->maxmsg)
        types |= POLL_WRITE;
    return types;
}
static const struct fd_ops mqfd_ops = {
    .read = mqfd_read,
    .poll = mqfd_poll,
    .write = mqfd_write,
    .close = mqfd_close,
};

static lock_t shm_lock = LOCK_INITIALIZER;
static cond_t msg_cond = COND_INITIALIZER;
static cond_t sem_cond = COND_INITIALIZER;
static cond_t mq_cond = COND_INITIALIZER;
// wait_for measures its slices on the monotonic clock, which a condition
// gets from cond_init only: on Linux the static initializer's is the wall
// clock, so every slice ended at once and each wait spun (and a timed one
// ended at once).
static void __attribute__((constructor)) init_ipc_conds(void) {
    cond_init(&msg_cond);
    cond_init(&sem_cond);
    cond_init(&mq_cond);
}
static struct mq_queue *mq_queues;

static struct mq_queue *mq_find_name(const char *name) {
    for (struct mq_queue *queue = mq_queues; queue; queue = queue->next)
        if (!queue->unlinked && strcmp(queue->name, name) == 0)
            return queue;
    return NULL;
}

static void mq_free_messages(struct mq_queue *queue) {
    struct mq_message *msg = queue->messages;
    while (msg != NULL) {
        struct mq_message *next = msg->next;
        free(msg->data);
        free(msg);
        msg = next;
    }
}

// Ends the registration. One that starts a thread hears of it either way: the
// last byte tells the library's own thread whether a message came or there is
// nothing left to wait for. The socket never blocks here; it is only full
// when the program has written to it itself.
static void mq_end_notify(struct mq_queue *queue, char why) {
    queue->notify_group = NULL;
    if (queue->notify_event.method != SIGEV_THREAD_)
        return;
    queue->notify_cookie[NOTIFY_COOKIE_LEN_ - 1] = why;
    send(queue->notify_socket, queue->notify_cookie, NOTIFY_COOKIE_LEN_, MSG_DONTWAIT);
    close(queue->notify_socket);
}

static void mq_maybe_free_unlocked(struct mq_queue *queue) {
    if (!queue->unlinked || queue->open_count > 0)
        return;
    struct mq_queue **qp = &mq_queues;
    while (*qp != NULL && *qp != queue)
        qp = &(*qp)->next;
    if (*qp == queue)
        *qp = queue->next;
    if (queue->notify_group != NULL)
        mq_end_notify(queue, NOTIFY_REMOVED_);
    mq_free_messages(queue);
    free(queue);
    mq_queue_count--;
}

static void mq_fill_attr(struct fd *fd, struct mq_attr_ *attr) {
    struct mq_queue *queue = fd->data;
    *attr = (struct mq_attr_) {.flags = fd->flags & O_NONBLOCK_};
    attr->maxmsg = queue->maxmsg;
    attr->msgsize = queue->msgsize;
    attr->curmsgs = queue->curmsgs;
}

// Wakes the polls watching the queue. Caller holds shm_lock, which comes
// before the poll locks (nothing takes shm_lock under a poll lock).
static void mq_wake_locked(struct mq_queue *queue) {
    for (struct mq_watch *w = queue->watchers; w != NULL; w = w->next)
        poll_wakeup(w->fd, POLL_READ | POLL_WRITE);
}

// Drops the registration for notifications of a process that ends or closes
// the queue.
static void mq_forget_notify(struct mq_queue *queue, struct tgroup *group) {
    if (queue->notify_group == group)
        mq_end_notify(queue, NOTIFY_REMOVED_);
}

void mq_descriptor_closed(struct fd *fd) {
    if (fd->ops != &mqfd_ops || current == NULL)
        return;
    lock(&shm_lock);
    if (fd->data != NULL)
        mq_forget_notify(fd->data, current->group);
    unlock(&shm_lock);
}

static int mqfd_close(struct fd *fd) {
    lock(&shm_lock);
    struct mq_queue *queue = fd->data;
    if (queue != NULL) {
        for (struct mq_watch **w = &queue->watchers; *w != NULL; w = &(*w)->next) {
            if ((*w)->fd == fd) {
                struct mq_watch *gone = *w;
                *w = gone->next;
                free(gone);
                break;
            }
        }
        queue->open_count--;
        mq_maybe_free_unlocked(queue);
    }
    unlock(&shm_lock);
    return 0;
}

// The deadline in abs_timeout_addr, on the wall clock, or no deadline.
static int mq_read_deadline(addr_t abs_timeout_addr, struct timespec *deadline, bool *timed) {
    *timed = abs_timeout_addr != 0;
    if (!*timed)
        return 0;
    struct timespec_ ts;
    if (user_get(abs_timeout_addr, ts))
        return _EFAULT;
    if ((int64_t) ts.sec < 0 || (int64_t) ts.nsec < 0 || (int64_t) ts.nsec >= 1000000000)
        return _EINVAL;
    *deadline = (struct timespec) {.tv_sec = ts.sec, .tv_nsec = ts.nsec};
    return 0;
}

// Waits for the queue to change, with shm_lock held.
static int mq_wait(struct fd *fd, const struct timespec *deadline) {
    if (fd->flags & O_NONBLOCK_)
        return _EAGAIN;
    struct timespec timeout, *timeout_ptr = NULL;
    if (deadline != NULL) {
        timeout = timespec_subtract(*deadline, timespec_now(CLOCK_REALTIME));
        if (!timespec_positive(timeout))
            return _ETIMEDOUT;
        timeout_ptr = &timeout;
    }
    current->blocking = true;
    int err = wait_for(&mq_cond, &shm_lock, timeout_ptr);
    current->blocking = false;
    return err == _ETIMEDOUT ? 0 : err; // looked at again above
}

// Puts a message in, taking its data over when it succeeds.
static int mq_send(struct fd *fd, char *data, size_t size, uint_t prio, const struct timespec *deadline) {
    struct mq_message *msg = calloc(1, sizeof(*msg));
    if (msg == NULL)
        return _ENOMEM;
    *msg = (struct mq_message) {.data = data, .size = size, .prio = prio};
    struct mq_queue *queue = fd->data;
    lock(&shm_lock);
    while (queue->curmsgs >= queue->maxmsg) {
        int err = mq_wait(fd, deadline);
        if (err < 0) {
            unlock(&shm_lock);
            free(msg);
            return err;
        }
    }
    // By priority, and in order of arrival within one.
    struct mq_message **slot = &queue->messages;
    while (*slot != NULL && (*slot)->prio >= prio)
        slot = &(*slot)->next;
    msg->next = *slot;
    *slot = msg;
    bool was_empty = queue->curmsgs++ == 0;
    // One notification for each registration, and none when a receiver is
    // waiting to take the message.
    struct sigevent_ event = {.method = SIGEV_NONE_};
    pid_t_ notify_pid = 0;
    unsigned notify_exec_count = 0;
    struct tgroup *notify_group = queue->notify_group; // to compare with only
    if (was_empty && queue->notify_group != NULL && queue->receivers == 0) {
        event = queue->notify_event;
        notify_pid = queue->notify_pid;
        notify_exec_count = queue->notify_exec_count;
        mq_end_notify(queue, NOTIFY_WOKENUP_);
    }
    notify(&mq_cond);
    mq_wake_locked(queue);
    unlock(&shm_lock);

    if (event.method == SIGEV_SIGNAL_ && event.signo != 0) {
        lock(&pids_lock);
        struct task *task = pid_get_task(notify_pid);
        // Not a program it has started since shm_lock was dropped: that one
        // may have other ids, and has not asked.
        if (task != NULL && task->group == notify_group && task->group->exec_count == notify_exec_count)
            send_process_signal_locked(task, event.signo, (struct siginfo_) {
                .code = SI_MESGQ_,
                .rt.pid = current->tgid,
                .rt.uid = current->uid,
                .rt.value = event.value,
            });
        unlock(&pids_lock);
    }
    return 0;
}

// Takes the first message out; the caller frees it.
static int mq_receive(struct fd *fd, const struct timespec *deadline, struct mq_message **out) {
    struct mq_queue *queue = fd->data;
    lock(&shm_lock);
    while (queue->messages == NULL) {
        queue->receivers++;
        int err = mq_wait(fd, deadline);
        queue->receivers--;
        if (err < 0) {
            unlock(&shm_lock);
            return err;
        }
    }
    struct mq_message *msg = queue->messages;
    queue->messages = msg->next;
    queue->curmsgs--;
    notify(&mq_cond);
    mq_wake_locked(queue);
    unlock(&shm_lock);
    *out = msg;
    return 0;
}

static ssize_t mqfd_read(struct fd *fd, void *buf, size_t bufsize) {
    struct mq_queue *queue = fd->data;
    if (queue == NULL || (fd->flags & O_ACCMODE_) == O_WRONLY_)
        return _EBADF;
    if ((int64_t) bufsize < queue->msgsize)
        return _EMSGSIZE;
    struct mq_message *msg;
    int err = mq_receive(fd, NULL, &msg);
    if (err < 0)
        return err;
    size_t size = msg->size;
    memcpy(buf, msg->data, size);
    free(msg->data);
    free(msg);
    return size;
}

static ssize_t mqfd_write(struct fd *fd, const void *buf, size_t bufsize) {
    struct mq_queue *queue = fd->data;
    if (queue == NULL || (fd->flags & O_ACCMODE_) == O_RDONLY_)
        return _EBADF;
    if ((int64_t) bufsize > queue->msgsize)
        return _EMSGSIZE;
    char *data = malloc(bufsize ? bufsize : 1);
    if (data == NULL)
        return _ENOMEM;
    memcpy(data, buf, bufsize);
    int err = mq_send(fd, data, bufsize, 0, NULL);
    if (err < 0) {
        free(data);
        return err;
    }
    return bufsize;
}

int_t sys_mq_open(addr_t name_addr, int_t oflag, mode_t_ mode, addr_t attr_addr) {
    char name[256];
    int path_err = user_read_path(name_addr, name, sizeof(name));
    if (path_err < 0)
        return path_err;
    STRACE("mq_open(\"%s\", %#x, %#x, %#llx)", name, oflag, mode, (unsigned long long)attr_addr);
    if (name[0] == '\0')
        return _ENOENT;
    if (strchr(name, '/') != NULL)
        return _EACCES;
    struct mq_attr_ attr = {.maxmsg = mq_msg_default, .msgsize = mq_msgsize_default};
    if (attr_addr != 0 && user_get(attr_addr, attr))
        return _EFAULT;
    int err = fd_check_free();
    if (err < 0)
        return err;
    lock(&shm_lock);
    struct mq_queue *queue = mq_find_name(name);
    if (queue == NULL) {
        if (!(oflag & O_CREAT_))
            err = _ENOENT;
        else if (attr.maxmsg <= 0 || attr.msgsize <= 0 ||
                attr.maxmsg > (superuser() ? MQ_HARD_MAXMSG : mq_msg_max) ||
                attr.msgsize > (superuser() ? MQ_HARD_MSGSIZE : mq_msgsize_max))
            err = _EINVAL;
        else if (mq_queue_count >= mq_queues_max && !superuser())
            err = _ENOSPC;
        else if ((queue = calloc(1, sizeof(*queue))) == NULL)
            err = _ENOMEM;
        if (err == 0) {
            strlcpy(queue->name, name, sizeof(queue->name));
            queue->maxmsg = attr.maxmsg;
            queue->msgsize = attr.msgsize;
            queue->uid = current->fsuid;
            queue->gid = current->fsgid;
            queue->mode = mode & 0777 & ~current->fs->umask;
            queue->next = mq_queues;
            mq_queues = queue;
            mq_queue_count++;
        }
    } else if ((oflag & O_CREAT_) && (oflag & O_EXCL_)) {
        err = _EEXIST;
    } else {
        static const int wanted[] = {[O_RDONLY_] = AC_R, [O_WRONLY_] = AC_W, [O_RDWR_] = AC_R | AC_W};
        struct statbuf stat = {.uid = queue->uid, .gid = queue->gid, .mode = S_IFREG | queue->mode};
        if ((oflag & O_ACCMODE_) == O_ACCMODE_)
            err = _EINVAL;
        else
            err = access_check(&stat, wanted[oflag & O_ACCMODE_]);
    }
    if (err < 0) {
        unlock(&shm_lock);
        return err;
    }
    queue->open_count++;
    unlock(&shm_lock);
    struct fd *fd = adhoc_fd_create(&mqfd_ops);
    if (fd == NULL) {
        lock(&shm_lock);
        queue->open_count--;
        mq_maybe_free_unlocked(queue);
        unlock(&shm_lock);
        return _ENOMEM;
    }
    fd->data = queue;
    fd->flags = oflag & O_ACCMODE_;
    fd->stat.mode = S_IFREG | queue->mode;
    struct mq_watch *watch = malloc(sizeof(*watch));
    if (watch == NULL) {
        fd_close(fd);
        return _ENOMEM;
    }
    watch->fd = fd;
    lock(&shm_lock);
    watch->next = queue->watchers;
    queue->watchers = watch;
    unlock(&shm_lock);
    return f_install(fd, oflag);
}

int_t sys_mq_unlink(addr_t name_addr) {
    char name[256];
    int path_err = user_read_path(name_addr, name, sizeof(name));
    if (path_err < 0)
        return path_err;
    STRACE("mq_unlink(\"%s\")", name);
    lock(&shm_lock);
    struct mq_queue *queue = mq_find_name(name);
    if (queue == NULL) {
        unlock(&shm_lock);
        return _ENOENT;
    }
    if (!superuser() && current->euid != queue->uid) {
        unlock(&shm_lock);
        return _EPERM; // Linux's folder of queues is sticky
    }
    queue->unlinked = 1;
    mq_maybe_free_unlocked(queue);
    unlock(&shm_lock);
    return 0;
}

int_t sys_mq_timedsend(fd_t mqdes, addr_t msg_ptr, size_t msg_len, uint_t msg_prio, addr_t abs_timeout_addr) {
    STRACE("mq_timedsend(%d, %#llx, %#zx, %u, %#llx)", mqdes, (unsigned long long)msg_ptr, msg_len, msg_prio, (unsigned long long)abs_timeout_addr);
    struct timespec deadline;
    bool timed;
    int err = mq_read_deadline(abs_timeout_addr, &deadline, &timed);
    if (err < 0)
        return err;
    if (msg_prio >= MQ_PRIO_MAX_)
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(mqdes);
    if (fd == NULL || fd->ops != &mqfd_ops || (fd->flags & O_ACCMODE_) == O_RDONLY_)
        return _EBADF;
    struct mq_queue *queue = fd->data;
    if (msg_len > (size_t) queue->msgsize) // set once, when it was made
        return _EMSGSIZE;
    char *data = malloc(msg_len ? msg_len : 1);
    if (data == NULL)
        return _ENOMEM;
    err = user_read(msg_ptr, data, msg_len) ? _EFAULT : mq_send(fd, data, msg_len, msg_prio, timed ? &deadline : NULL);
    if (err < 0)
        free(data);
    return err;
}

ssize_t sys_mq_timedreceive(fd_t mqdes, addr_t msg_ptr, size_t msg_len, addr_t msg_prio_addr, addr_t abs_timeout_addr) {
    STRACE("mq_timedreceive(%d, %#llx, %#zx, %#llx, %#llx)", mqdes, (unsigned long long)msg_ptr, msg_len, (unsigned long long)msg_prio_addr, (unsigned long long)abs_timeout_addr);
    struct timespec deadline;
    bool timed;
    int err = mq_read_deadline(abs_timeout_addr, &deadline, &timed);
    if (err < 0)
        return err;
    struct fd *fd FD_REF = f_get_retained(mqdes);
    if (fd == NULL || fd->ops != &mqfd_ops || (fd->flags & O_ACCMODE_) == O_WRONLY_)
        return _EBADF;
    if (msg_len < (size_t) ((struct mq_queue *) fd->data)->msgsize)
        return _EMSGSIZE;
    struct mq_message *msg;
    err = mq_receive(fd, timed ? &deadline : NULL, &msg);
    if (err < 0)
        return err;
    ssize_t res = msg->size;
    if (user_write(msg_ptr, msg->data, msg->size) || (msg_prio_addr != 0 && user_put(msg_prio_addr, msg->prio)))
        res = _EFAULT;
    free(msg->data);
    free(msg);
    return res;
}

int_t sys_mq_notify(fd_t mqdes, addr_t notification_addr) {
    STRACE("mq_notify(%d, %#llx)", mqdes, (unsigned long long) notification_addr);
    struct sigevent_ event;
    if (notification_addr != 0) {
        if (user_get(notification_addr, event))
            return _EFAULT;
        if (event.method != SIGEV_NONE_ && event.method != SIGEV_SIGNAL_ && event.method != SIGEV_THREAD_)
            return _EINVAL;
        if (event.method == SIGEV_SIGNAL_ && (event.signo < 0 || event.signo >= NUM_SIGS))
            return _EINVAL;
    }
    // How a C library starts a thread for a message: a thread of its own
    // reads a netlink socket, whose number is in place of the signal's, and
    // the value points to what the kernel is to send there.
    int host_socket = -1;
    char cookie[NOTIFY_COOKIE_LEN_];
    if (notification_addr != 0 && event.method == SIGEV_THREAD_) {
        if (user_read(event.value.sv_ptr, cookie, sizeof(cookie)))
            return _EFAULT;
        host_socket = netlink_notify_socket(event.signo);
        if (host_socket < 0)
            return host_socket;
    }
    struct fd *fd FD_REF = f_get_retained(mqdes);
    if (fd == NULL || fd->ops != &mqfd_ops) {
        if (host_socket >= 0)
            close(host_socket);
        return _EBADF;
    }
    lock(&pids_lock);
    unsigned exec_count = current->group->exec_count;
    unlock(&pids_lock);
    struct mq_queue *queue = fd->data;
    int err = 0;
    lock(&shm_lock);
    if (notification_addr == 0) {
        mq_forget_notify(queue, current->group);
    } else if (queue->notify_group != NULL) {
        err = _EBUSY;
    } else {
        queue->notify_group = current->group;
        queue->notify_pid = current->tgid;
        queue->notify_exec_count = exec_count;
        queue->notify_event = event;
        queue->notify_socket = host_socket;
        if (host_socket >= 0)
            memcpy(queue->notify_cookie, cookie, sizeof(cookie));
        host_socket = -1;
    }
    unlock(&shm_lock);
    if (host_socket >= 0)
        close(host_socket);
    return err;
}

int_t sys_mq_getsetattr(fd_t mqdes, addr_t newattr_addr, addr_t oldattr_addr) {
    STRACE("mq_getsetattr(%d, %#llx, %#llx)", mqdes, (unsigned long long) newattr_addr, (unsigned long long) oldattr_addr);
    struct mq_attr_ newattr, old;
    if (newattr_addr != 0) {
        if (user_get(newattr_addr, newattr))
            return _EFAULT;
        if (newattr.flags & ~O_NONBLOCK_)
            return _EINVAL;
    }
    struct fd *fd FD_REF = f_get_retained(mqdes);
    if (fd == NULL || fd->ops != &mqfd_ops)
        return _EBADF;
    lock(&shm_lock);
    mq_fill_attr(fd, &old);
    if (newattr_addr != 0)
        fd->flags = (fd->flags & ~O_NONBLOCK_) | newattr.flags;
    unlock(&shm_lock);
    if (oldattr_addr != 0 && user_put(oldattr_addr, old))
        return _EFAULT;
    return 0;
}

// --- System V IPC ---
//
// Queues, semaphore sets and segments share their naming and permissions, as
// on Linux: an object has an index, the lowest one free, and its id is made
// from the index and a counter, so that an id is not used again soon.
// Everything here is locked by shm_lock.

#define IPC_INDEX_BITS 15
#define IPC_INDEX(id) ((id) & ((1 << IPC_INDEX_BITS) - 1))

struct ipc_object {
    struct ipc_object *next; // by index
    int id;
    int key;
    uid_t_ uid, gid, cuid, cgid;
    mode_t_ mode;
    bool removed; // no longer found by key or id
};

struct ipc_table {
    struct ipc_object *objects;
    int count, max;
    _Atomic int *setting; // the most objects, when it can be changed
    unsigned seq;
    _Atomic int *next_id;
};

struct msg_message {
    int64_t type;
    size_t size;
    char *data;
    struct msg_message *next;
};

struct msg_queue {
    struct ipc_object ipc;
    struct msg_message *messages;
    uint64_t bytes, count, max_bytes;
    int64_t send_time, receive_time, change_time;
    pid_t_ send_pid, receive_pid;
};

struct sem {
    int value;
    pid_t_ pid;
    int waiting_more, waiting_zero; // GETNCNT, GETZCNT
};

struct sem_set {
    struct ipc_object ipc;
    int nsems;
    struct sem *sems;
    int64_t op_time, change_time;
};

// What a process's SEM_UNDO operations on a set add up to, given back when
// the process ends.
struct sem_undo {
    struct sem_undo *next;
    struct tgroup *group;
    int semid;
    int nsems;
    int adjust[];
};

struct shm_segment {
    struct ipc_object ipc;
    size_t size;
    pages_t pages;
    int fd;
    uint64_t serial;
    uint64_t attached;
    int64_t attach_time, detach_time, change_time;
    pid_t_ creator, last_pid;
};

struct shm_attach {
    struct shm_attach *next;
    struct mm *mm;
    addr_t addr;
    pages_t pages;
    struct shm_segment *segment;
    const struct data *data; // of its mapping, to tell it from another of the segment
};

#define SEMVMX 32767

_Atomic int ipc_msg_next_id = -1, ipc_sem_next_id = -1, ipc_shm_next_id = -1;
_Atomic int ipc_msgmni = IPC_MSGMNI, ipc_shmmni = IPC_SHMMNI;
static struct ipc_table msg_table = {.setting = &ipc_msgmni, .next_id = &ipc_msg_next_id};
static struct ipc_table sem_table = {.max = IPC_SEMMNI, .next_id = &ipc_sem_next_id};
static struct ipc_table shm_table = {.setting = &ipc_shmmni, .next_id = &ipc_shm_next_id};
static struct sem_undo *sem_undos;
static struct shm_attach *shm_attaches;

static int64_t ipc_time(void) {
    return time(NULL);
}

// A removed segment is found by its id until its last attachment goes.
static struct ipc_object *ipc_find_id(struct ipc_table *table, int id) {
    if (id < 0)
        return NULL;
    for (struct ipc_object *obj = table->objects; obj != NULL; obj = obj->next)
        if (obj->id == id && (!obj->removed || table == &shm_table))
            return obj;
    return NULL;
}

static struct ipc_object *ipc_find_index(struct ipc_table *table, int index) {
    for (struct ipc_object *obj = table->objects; obj != NULL; obj = obj->next)
        if (IPC_INDEX(obj->id) == index)
            return obj;
    return NULL;
}

static int ipc_highest_index(struct ipc_table *table) {
    int highest = 0;
    for (struct ipc_object *obj = table->objects; obj != NULL; obj = obj->next)
        highest = IPC_INDEX(obj->id);
    return highest;
}

// Whether the caller may do what flag asks for, permission bits as open has.
static bool ipc_allowed(struct ipc_object *obj, int flag) {
    if (superuser())
        return true;
    unsigned requested = (flag >> 6) | (flag >> 3) | flag;
    unsigned granted = obj->mode;
    if (current->euid == obj->cuid || current->euid == obj->uid)
        granted >>= 6;
    else if (current_in_group(obj->cgid) || current_in_group(obj->gid))
        granted >>= 3;
    return !(requested & ~granted & 7);
}

static bool ipc_owned(struct ipc_object *obj) {
    return superuser() || current->euid == obj->cuid || current->euid == obj->uid;
}

// The lookup half of msgget, semget and shmget: 0 with *found set, or
// NULL when one is to be made.
static int ipc_get(struct ipc_table *table, int key, int flags, struct ipc_object **found) {
    *found = NULL;
    if (key == IPC_PRIVATE_)
        return 0;
    for (struct ipc_object *obj = table->objects; obj != NULL; obj = obj->next) {
        if (obj->key != key || obj->removed)
            continue;
        if ((flags & IPC_CREAT_) && (flags & IPC_EXCL_))
            return _EEXIST;
        *found = obj;
        return 0;
    }
    return flags & IPC_CREAT_ ? 0 : _ENOENT;
}

// Gives obj an id and links it in, or _ENOSPC at the limit.
static int ipc_add(struct ipc_table *table, struct ipc_object *obj, int key, int flags) {
    if (table->count >= (table->setting != NULL ? atomic_load(table->setting) : table->max))
        return _ENOSPC;
    int index = 0;
    struct ipc_object **link = &table->objects;
    int wanted = atomic_exchange(table->next_id, -1);
    if (wanted >= 0 && ipc_find_index(table, IPC_INDEX(wanted)) == NULL) {
        while (*link != NULL && IPC_INDEX((*link)->id) < IPC_INDEX(wanted))
            link = &(*link)->next;
        obj->id = wanted;
    } else {
        while (*link != NULL && IPC_INDEX((*link)->id) == index) {
            link = &(*link)->next;
            index++;
        }
        obj->id = (int) (table->seq << IPC_INDEX_BITS | index);
        table->seq = (table->seq + 1) & 0xffff;
    }
    obj->key = key;
    obj->uid = obj->cuid = current->euid;
    obj->gid = obj->cgid = current->egid;
    obj->mode = flags & 0777;
    obj->next = *link;
    *link = obj;
    table->count++;
    return 0;
}

static void ipc_remove(struct ipc_table *table, struct ipc_object *obj) {
    struct ipc_object **link = &table->objects;
    while (*link != obj)
        link = &(*link)->next;
    *link = obj->next;
    table->count--;
}

static struct guest_ipc_perm ipc_perm(struct ipc_object *obj) {
    return (struct guest_ipc_perm) {
        .key = obj->key,
        .uid = obj->uid,
        .gid = obj->gid,
        .cuid = obj->cuid,
        .cgid = obj->cgid,
        .mode = obj->mode,
        .seq = obj->id >> IPC_INDEX_BITS,
    };
}

static void ipc_set_perm(struct ipc_object *obj, const struct guest_ipc_perm *perm) {
    obj->uid = perm->uid;
    obj->gid = perm->gid;
    obj->mode = (obj->mode & ~0777) | (perm->mode & 0777);
}

// The object a *_STAT, *_STAT_ANY or IPC_STAT command means, by index or by
// id, and what the call returns for it.
static int ipc_stat_find(struct ipc_table *table, int id, bool by_index, bool any, struct ipc_object **obj) {
    if (id < 0)
        return _EINVAL;
    *obj = by_index ? ipc_find_index(table, id) : ipc_find_id(table, id);
    if (*obj == NULL)
        return _EINVAL;
    if (!any && !ipc_allowed(*obj, 0444))
        return _EACCES;
    return by_index ? (*obj)->id : 0;
}

// --- Message queues ---

struct guest_msqid_ds {
    struct guest_ipc_perm perm;
    int64_t send_time;
    int64_t receive_time;
    int64_t change_time;
    uint64_t bytes;
    uint64_t count;
    uint64_t max_bytes;
    int32_t send_pid;
    int32_t receive_pid;
    uint64_t pad1;
    uint64_t pad2;
};

struct guest_msginfo {
    int32_t msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
    uint16_t msgseg;
};

static void msg_free(struct msg_message *msg) {
    if (msg != NULL)
        free(msg->data);
    free(msg);
}

int_t sys_msgget(int_t key, int_t msgflg) {
    STRACE("msgget(%#x, %#x)", key, msgflg);
    lock(&shm_lock);
    struct ipc_object *obj;
    int res = ipc_get(&msg_table, key, msgflg, &obj);
    if (res == 0 && obj != NULL) {
        res = ipc_allowed(obj, msgflg) ? obj->id : _EACCES;
    } else if (res == 0) {
        struct msg_queue *queue = calloc(1, sizeof(*queue));
        res = queue == NULL ? _ENOMEM : ipc_add(&msg_table, &queue->ipc, key, msgflg);
        if (res == 0) {
            queue->max_bytes = IPC_MSGMNB;
            queue->change_time = ipc_time();
            res = queue->ipc.id;
        } else {
            free(queue);
        }
    }
    unlock(&shm_lock);
    return res;
}

static int msg_info(int_t cmd, addr_t buf_addr) {
    struct guest_msginfo info = {
        .msgpool = IPC_MSGMNI * IPC_MSGMNB / 1024, .msgmap = IPC_MSGMNB, .msgmax = IPC_MSGMAX, .msgmnb = IPC_MSGMNB,
        .msgmni = ipc_msgmni, .msgssz = 16, .msgtql = IPC_MSGMNB, .msgseg = 0xffff,
    };
    lock(&shm_lock);
    if (cmd == MSG_INFO_) {
        info.msgpool = msg_table.count;
        info.msgmap = info.msgtql = 0;
        for (struct ipc_object *obj = msg_table.objects; obj != NULL; obj = obj->next) {
            info.msgmap += ((struct msg_queue *) obj)->count;
            info.msgtql += ((struct msg_queue *) obj)->bytes;
        }
    }
    int highest = ipc_highest_index(&msg_table);
    unlock(&shm_lock);
    return user_put(buf_addr, info) ? _EFAULT : highest;
}

int_t sys_msgctl(int_t msqid, int_t cmd, addr_t buf_addr) {
    STRACE("msgctl(%d, %d, %#llx)", msqid, cmd, (unsigned long long) buf_addr);
    if (msqid < 0 || cmd < 0)
        return _EINVAL;
    int res;
    struct ipc_object *obj;
    struct guest_msqid_ds ds = {0};
    switch (cmd) {
        case IPC_INFO_:
        case MSG_INFO_:
            return msg_info(cmd, buf_addr);

        case IPC_STAT_:
        case MSG_STAT_:
        case MSG_STAT_ANY_:
            lock(&shm_lock);
            res = ipc_stat_find(&msg_table, msqid, cmd != IPC_STAT_, cmd == MSG_STAT_ANY_, &obj);
            if (res >= 0) {
                struct msg_queue *queue = (struct msg_queue *) obj;
                ds = (struct guest_msqid_ds) {
                    .perm = ipc_perm(obj),
                    .send_time = queue->send_time,
                    .receive_time = queue->receive_time,
                    .change_time = queue->change_time,
                    .bytes = queue->bytes,
                    .count = queue->count,
                    .max_bytes = queue->max_bytes,
                    .send_pid = queue->send_pid,
                    .receive_pid = queue->receive_pid,
                };
            }
            unlock(&shm_lock);
            if (res >= 0 && user_put(buf_addr, ds))
                return _EFAULT;
            return res;

        case IPC_SET_:
            if (user_get(buf_addr, ds))
                return _EFAULT;
            // fallthrough
        case IPC_RMID_:
            lock(&shm_lock);
            res = 0;
            obj = ipc_find_id(&msg_table, msqid);
            if (obj == NULL) {
                res = _EINVAL;
            } else if (!ipc_owned(obj)) {
                res = _EPERM;
            } else if (cmd == IPC_SET_) {
                struct msg_queue *queue = (struct msg_queue *) obj;
                if (ds.max_bytes > IPC_MSGMNB && !superuser()) {
                    res = _EPERM;
                } else {
                    ipc_set_perm(obj, &ds.perm);
                    queue->max_bytes = ds.max_bytes;
                    queue->change_time = ipc_time();
                }
            } else {
                struct msg_queue *queue = (struct msg_queue *) obj;
                ipc_remove(&msg_table, obj);
                struct msg_message *msg = queue->messages;
                while (msg != NULL) {
                    struct msg_message *next = msg->next;
                    msg_free(msg);
                    msg = next;
                }
                free(queue);
            }
            // A larger queue may take a waiting message now, and a waiter
            // finds a removed one gone.
            notify(&msg_cond);
            unlock(&shm_lock);
            return res;
    }
    return _EINVAL;
}

// Waits for something about an object to change, with shm_lock held.
static int ipc_wait(cond_t *cond, struct timespec *timeout) {
    current->blocking = true;
    int err = wait_for(cond, &shm_lock, timeout);
    current->blocking = false;
    return err;
}

int_t sys_msgsnd(int_t msqid, addr_t msgp, size_t msgsz, int_t msgflg) {
    STRACE("msgsnd(%d, %#llx, %#zx, %#x)", msqid, (unsigned long long) msgp, msgsz, msgflg);
    int64_t type;
    if (user_get(msgp, type))
        return _EFAULT;
    if (msgsz > IPC_MSGMAX || msqid < 0 || type < 1)
        return _EINVAL;
    struct msg_message *msg = calloc(1, sizeof(*msg));
    if (msg == NULL)
        return _ENOMEM;
    msg->type = type;
    msg->size = msgsz;
    msg->data = malloc(msgsz ? msgsz : 1);
    if (msg->data == NULL) {
        msg_free(msg);
        return _ENOMEM;
    }
    if (user_read(msgp + sizeof(type), msg->data, msgsz)) {
        msg_free(msg);
        return _EFAULT;
    }

    lock(&shm_lock);
    int err = 0;
    struct msg_queue *queue;
    for (bool waited = false;; waited = true) {
        queue = (struct msg_queue *) ipc_find_id(&msg_table, msqid);
        if (queue == NULL)
            err = waited ? _EIDRM : _EINVAL;
        else if (!ipc_allowed(&queue->ipc, 0222))
            err = _EACCES;
        else if (queue->bytes + msgsz <= queue->max_bytes && queue->count + 1 <= queue->max_bytes)
            break;
        else if (msgflg & IPC_NOWAIT_)
            err = _EAGAIN;
        else
            err = ipc_wait(&msg_cond, NULL);
        if (err < 0) {
            unlock(&shm_lock);
            msg_free(msg);
            return err;
        }
    }
    struct msg_message **tail = &queue->messages;
    while (*tail != NULL)
        tail = &(*tail)->next;
    *tail = msg;
    queue->bytes += msgsz;
    queue->count++;
    queue->send_pid = current->tgid;
    queue->send_time = ipc_time();
    notify(&msg_cond);
    unlock(&shm_lock);
    return 0;
}

// Finds the message msgrcv is to take: the first of the type, the first of
// another type (MSG_EXCEPT), the first of the lowest type up to -type, or
// with MSG_COPY the one at that position.
static struct msg_message **msg_select(struct msg_queue *queue, int64_t type, int_t flags) {
    struct msg_message **best = NULL;
    int64_t position = 0;
    for (struct msg_message **link = &queue->messages; *link != NULL; link = &(*link)->next) {
        int64_t have = (*link)->type;
        if (flags & MSG_COPY_) {
            if (position++ == type)
                return link;
        } else if (type == 0 || (type > 0 && (flags & MSG_EXCEPT_ ? have != type : have == type))) {
            return link;
        } else if (type < 0 && (type == INT64_MIN || have <= -type) && (best == NULL || have < (*best)->type)) {
            best = link;
        }
    }
    return best;
}

ssize_t sys_msgrcv(int_t msqid, addr_t msgp, size_t msgsz, int64_t msgtyp, int_t msgflg) {
    STRACE("msgrcv(%d, %#llx, %#zx, %lld, %#x)", msqid, (unsigned long long) msgp, msgsz, (long long) msgtyp, msgflg);
    if (msqid < 0 || (ssize_t) msgsz < 0)
        return _EINVAL;
    if ((msgflg & MSG_COPY_) && ((msgflg & MSG_EXCEPT_) || !(msgflg & IPC_NOWAIT_)))
        return _EINVAL;
    lock(&shm_lock);
    struct msg_message copy = {0}, *msg;
    int err = 0;
    for (bool waited = false;; waited = true) {
        struct msg_queue *queue = (struct msg_queue *) ipc_find_id(&msg_table, msqid);
        struct msg_message **link = NULL;
        if (queue == NULL)
            err = waited ? _EIDRM : _EINVAL;
        else if (!ipc_allowed(&queue->ipc, 0444))
            err = _EACCES;
        else
            link = msg_select(queue, msgtyp, msgflg);
        if (link != NULL) {
            msg = *link;
            if (msg->size > msgsz && !(msgflg & MSG_NOERROR_)) {
                err = _E2BIG;
            } else if (msgflg & MSG_COPY_) {
                copy = *msg;
                copy.data = malloc(msg->size ? msg->size : 1);
                if (copy.data == NULL)
                    err = _ENOMEM;
                else
                    memcpy(copy.data, msg->data, msg->size);
                msg = &copy;
            } else {
                *link = msg->next;
                queue->bytes -= msg->size;
                queue->count--;
                queue->receive_pid = current->tgid;
                queue->receive_time = ipc_time();
                notify(&msg_cond); // there is room
            }
            break;
        }
        if (err == 0)
            err = msgflg & IPC_NOWAIT_ ? _ENOMSG : ipc_wait(&msg_cond, NULL);
        if (err < 0)
            break;
    }
    unlock(&shm_lock);
    if (err < 0)
        return err;
    ssize_t res = msg->size < msgsz ? msg->size : msgsz;
    if (user_put(msgp, msg->type) || user_write(msgp + sizeof(msg->type), msg->data, res))
        res = _EFAULT;
    if (msg == &copy)
        free(copy.data);
    else
        msg_free(msg);
    return res;
}

// --- Semaphores ---

struct guest_semid_ds {
    struct guest_ipc_perm perm;
    int64_t op_time;
    int64_t change_time;
    uint64_t nsems;
    uint64_t pad1;
    uint64_t pad2;
};

struct guest_seminfo {
    int32_t semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem;
};

int_t sys_semget(int_t key, int_t nsems, int_t semflg) {
    STRACE("semget(%#x, %d, %#x)", key, nsems, semflg);
    if (nsems < 0 || nsems > IPC_SEMMSL)
        return _EINVAL;
    lock(&shm_lock);
    struct ipc_object *obj;
    int res = ipc_get(&sem_table, key, semflg, &obj);
    if (res == 0 && obj != NULL) {
        if (nsems > ((struct sem_set *) obj)->nsems)
            res = _EINVAL;
        else
            res = ipc_allowed(obj, semflg) ? obj->id : _EACCES;
    } else if (res == 0 && nsems == 0) {
        res = _EINVAL;
    } else if (res == 0) {
        struct sem_set *set = calloc(1, sizeof(*set));
        if (set != NULL)
            set->sems = calloc(nsems, sizeof(*set->sems));
        res = set == NULL || set->sems == NULL ? _ENOMEM : ipc_add(&sem_table, &set->ipc, key, semflg);
        if (res == 0) {
            set->nsems = nsems;
            set->change_time = ipc_time();
            res = set->ipc.id;
        } else {
            if (set != NULL)
                free(set->sems);
            free(set);
        }
    }
    unlock(&shm_lock);
    return res;
}

static int sem_info(int_t cmd, addr_t buf_addr) {
    struct guest_seminfo info = {
        .semmap = IPC_SEMMNS, .semmni = IPC_SEMMNI, .semmns = IPC_SEMMNS, .semmnu = IPC_SEMMNS, .semmsl = IPC_SEMMSL,
        .semopm = IPC_SEMOPM, .semume = IPC_SEMOPM, .semusz = 20, .semvmx = SEMVMX, .semaem = SEMVMX,
    };
    lock(&shm_lock);
    if (cmd == SEM_INFO_) {
        info.semusz = sem_table.count;
        info.semaem = 0;
        for (struct ipc_object *obj = sem_table.objects; obj != NULL; obj = obj->next)
            info.semaem += ((struct sem_set *) obj)->nsems;
    }
    int highest = ipc_highest_index(&sem_table);
    unlock(&shm_lock);
    return user_put(buf_addr, info) ? _EFAULT : highest;
}

// Forgets what the processes were to give back to a set, or to one
// semaphore of it: it was removed, or its value set.
static void sem_undo_forget(int semid, int semnum) {
    for (struct sem_undo **link = &sem_undos; *link != NULL;) {
        struct sem_undo *undo = *link;
        if (undo->semid == semid && semnum < 0) {
            *link = undo->next;
            free(undo);
            continue;
        }
        if (undo->semid == semid)
            undo->adjust[semnum] = 0;
        link = &undo->next;
    }
}

int_t sys_semctl(int_t semid, int_t semnum, int_t cmd, addr_t arg) {
    STRACE("semctl(%d, %d, %d, %#llx)", semid, semnum, cmd, (unsigned long long) arg);
    if (semid < 0)
        return _EINVAL;
    int res = 0;
    struct ipc_object *obj;
    struct sem_set *set;
    struct guest_semid_ds ds = {0};
    unsigned short *values = NULL;
    switch (cmd) {
        case IPC_INFO_:
        case SEM_INFO_:
            return sem_info(cmd, arg);

        case IPC_STAT_:
        case SEM_STAT_:
        case SEM_STAT_ANY_:
            lock(&shm_lock);
            res = ipc_stat_find(&sem_table, semid, cmd != IPC_STAT_, cmd == SEM_STAT_ANY_, &obj);
            if (res >= 0) {
                set = (struct sem_set *) obj;
                ds.perm = ipc_perm(obj);
                ds.op_time = set->op_time;
                ds.change_time = set->change_time;
                ds.nsems = set->nsems;
            }
            unlock(&shm_lock);
            if (res >= 0 && user_put(arg, ds))
                return _EFAULT;
            return res;

        case IPC_SET_:
            if (user_get(arg, ds))
                return _EFAULT;
            // fallthrough
        case IPC_RMID_:
            lock(&shm_lock);
            set = (struct sem_set *) ipc_find_id(&sem_table, semid);
            if (set == NULL) {
                res = _EINVAL;
            } else if (!ipc_owned(&set->ipc)) {
                res = _EPERM;
            } else if (cmd == IPC_SET_) {
                ipc_set_perm(&set->ipc, &ds.perm);
                set->change_time = ipc_time();
            } else {
                ipc_remove(&sem_table, &set->ipc);
                sem_undo_forget(semid, -1);
                free(set->sems);
                free(set);
                notify(&sem_cond);
            }
            unlock(&shm_lock);
            return res;

        case GETVAL_:
        case GETPID_:
        case GETNCNT_:
        case GETZCNT_:
        case SETVAL_: {
            int value = (int) arg;
            if (cmd == SETVAL_ && (value < 0 || value > SEMVMX))
                return _ERANGE;
            lock(&shm_lock);
            set = (struct sem_set *) ipc_find_id(&sem_table, semid);
            if (set == NULL || (cmd == SETVAL_ && (semnum < 0 || semnum >= set->nsems))) {
                res = _EINVAL;
            } else if (!ipc_allowed(&set->ipc, cmd == SETVAL_ ? 0222 : 0444)) {
                res = _EACCES;
            } else if (semnum < 0 || semnum >= set->nsems) {
                res = _EINVAL;
            } else {
                struct sem *sem = &set->sems[semnum];
                switch (cmd) {
                    case GETVAL_: res = sem->value; break;
                    case GETPID_: res = sem->pid; break;
                    case GETNCNT_: res = sem->waiting_more; break;
                    case GETZCNT_: res = sem->waiting_zero; break;
                    case SETVAL_:
                        sem->value = value;
                        sem->pid = current->tgid;
                        set->change_time = ipc_time();
                        sem_undo_forget(semid, semnum);
                        notify(&sem_cond);
                        break;
                }
            }
            unlock(&shm_lock);
            return res;
        }

        case GETALL_:
        case SETALL_: {
            lock(&shm_lock);
            set = (struct sem_set *) ipc_find_id(&sem_table, semid);
            if (set == NULL)
                res = _EINVAL;
            else if (!ipc_allowed(&set->ipc, cmd == SETALL_ ? 0222 : 0444))
                res = _EACCES;
            int nsems = res < 0 ? 0 : set->nsems; // does not change
            size_t size = nsems * sizeof(values[0]);
            if (res == 0 && (values = malloc(size)) == NULL)
                res = _ENOMEM;
            if (res == 0 && cmd == GETALL_)
                for (int i = 0; i < nsems; i++)
                    values[i] = set->sems[i].value;
            unlock(&shm_lock);
            if (res == 0 && (cmd == GETALL_ ? user_write(arg, values, size) : user_read(arg, values, size)))
                res = _EFAULT;
            for (int i = 0; res == 0 && cmd == SETALL_ && i < nsems; i++)
                if (values[i] > SEMVMX)
                    res = _ERANGE;
            if (res == 0 && cmd == SETALL_) {
                lock(&shm_lock);
                set = (struct sem_set *) ipc_find_id(&sem_table, semid);
                if (set == NULL || set->nsems != nsems) { // or another set by now
                    res = _EIDRM;
                } else {
                    for (int i = 0; i < nsems; i++) {
                        set->sems[i].value = values[i];
                        set->sems[i].pid = current->tgid;
                        sem_undo_forget(semid, i);
                    }
                    set->change_time = ipc_time();
                    notify(&sem_cond);
                }
                unlock(&shm_lock);
            }
            free(values);
            return res;
        }
    }
    return _EINVAL;
}

static struct sem_undo *sem_undo_get(struct sem_set *set) {
    struct sem_undo *undo;
    for (undo = sem_undos; undo != NULL; undo = undo->next)
        if (undo->group == current->group && undo->semid == set->ipc.id)
            return undo;
    undo = calloc(1, sizeof(*undo) + set->nsems * sizeof(undo->adjust[0]));
    if (undo == NULL)
        return NULL;
    undo->group = current->group;
    undo->semid = set->ipc.id;
    undo->nsems = set->nsems;
    undo->next = sem_undos;
    sem_undos = undo;
    return undo;
}

// Does all of the operations, in their order, or none. Returns 0, an error,
// or 1 with *blocked set to the operation that has to wait.
static int sem_try_apply(struct sem_set *set, struct semop_ *ops, size_t nsops, struct sem_undo *undo, size_t *blocked) {
    int res = 0;
    size_t i;
    for (i = 0; i < nsops; i++) {
        struct sem *sem = &set->sems[ops[i].num];
        int value = sem->value + ops[i].op;
        if ((ops[i].op == 0 && sem->value != 0) || value < 0) {
            res = 1;
            *blocked = i;
            break;
        }
        int adjust = ops[i].flags & SEM_UNDO_ ? undo->adjust[ops[i].num] - ops[i].op : 0;
        if (value > SEMVMX || adjust > SEMVMX || adjust < -SEMVMX - 1) {
            res = _ERANGE;
            break;
        }
        if (ops[i].flags & SEM_UNDO_)
            undo->adjust[ops[i].num] = adjust;
        sem->value = value;
    }
    if (res == 0) {
        for (i = 0; i < nsops; i++)
            set->sems[ops[i].num].pid = current->tgid;
        set->op_time = ipc_time();
        return 0;
    }
    while (i-- > 0) {
        set->sems[ops[i].num].value -= ops[i].op;
        if (ops[i].flags & SEM_UNDO_)
            undo->adjust[ops[i].num] += ops[i].op;
    }
    return res;
}

int_t sys_semtimedop(int_t semid, addr_t sops_addr, size_t nsops, addr_t timeout_addr) {
    STRACE("semtimedop(%d, %#llx, %#zx, %#llx)", semid, (unsigned long long) sops_addr, nsops, (unsigned long long) timeout_addr);
    if (nsops < 1 || semid < 0)
        return _EINVAL;
    if (nsops > IPC_SEMOPM)
        return _E2BIG;
    struct semop_ *ops = malloc(sizeof(*ops) * nsops);
    if (ops == NULL)
        return _ENOMEM;
    int err = 0;
    if (user_read(sops_addr, ops, sizeof(*ops) * nsops))
        err = _EFAULT;
    // The timeout counts from the call, not from each wakeup: another
    // process's semop wakes every waiter.
    struct timespec timeout, deadline = {0};
    if (err == 0 && timeout_addr != 0) {
        struct timespec_ ts;
        if (user_get(timeout_addr, ts)) {
            err = _EFAULT;
        } else if ((int64_t) ts.sec < 0 || (int64_t) ts.nsec < 0 || (int64_t) ts.nsec >= 1000000000) {
            err = _EINVAL;
        } else {
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline = timespec_add_capped(deadline, (struct timespec) {.tv_sec = ts.sec, .tv_nsec = ts.nsec});
        }
    }
    if (err < 0) {
        free(ops);
        return err;
    }
    bool alter = false, undoes = false;
    int highest = 0;
    for (size_t i = 0; i < nsops; i++) {
        if (ops[i].num > highest)
            highest = ops[i].num;
        if (ops[i].op != 0)
            alter = true;
        if (ops[i].flags & SEM_UNDO_)
            undoes = true;
    }

    lock(&shm_lock);
    for (bool waited = false;; waited = true) {
        struct sem_set *set = (struct sem_set *) ipc_find_id(&sem_table, semid);
        struct sem_undo *undo = NULL;
        size_t blocked = 0;
        if (set == NULL)
            err = waited ? _EIDRM : _EINVAL;
        else if (highest >= set->nsems)
            err = _EFBIG;
        else if (!ipc_allowed(&set->ipc, alter ? 0222 : 0444))
            err = _EACCES;
        else if (undoes && (undo = sem_undo_get(set)) == NULL)
            err = _ENOMEM;
        else
            err = sem_try_apply(set, ops, nsops, undo, &blocked);
        if (err <= 0) {
            if (err == 0 && alter)
                notify(&sem_cond);
            break;
        }
        if (ops[blocked].flags & IPC_NOWAIT_) {
            err = _EAGAIN;
            break;
        }
        struct timespec *timeout_ptr = NULL;
        if (timeout_addr != 0) {
            timeout = timespec_subtract(deadline, timespec_now(CLOCK_MONOTONIC));
            if (!timespec_positive(timeout)) {
                err = _EAGAIN;
                break;
            }
            timeout_ptr = &timeout;
        }
        int num = ops[blocked].num;
        bool for_zero = ops[blocked].op == 0;
        struct sem *sem = &set->sems[num];
        (*(for_zero ? &sem->waiting_zero : &sem->waiting_more))++;
        err = ipc_wait(&sem_cond, timeout_ptr);
        set = (struct sem_set *) ipc_find_id(&sem_table, semid);
        // Another one may have the id by now (sem_next_id), with fewer.
        if (set != NULL && num < set->nsems) {
            sem = &set->sems[num];
            (*(for_zero ? &sem->waiting_zero : &sem->waiting_more))--;
        } else {
            err = _EIDRM;
        }
        if (err == _ETIMEDOUT)
            err = _EAGAIN;
        if (err < 0)
            break;
    }
    unlock(&shm_lock);
    free(ops);
    return err;
}

int_t sys_semop(int_t semid, addr_t sops_addr, size_t nsops) {
    return sys_semtimedop(semid, sops_addr, nsops, 0);
}

// A new program starts: the queues' descriptors close, and with them goes
// what the old one asked to be told.
void ipc_exec_group(struct tgroup *group) {
    lock(&shm_lock);
    for (struct mq_queue *queue = mq_queues; queue != NULL; queue = queue->next)
        mq_forget_notify(queue, group);
    unlock(&shm_lock);
}

void ipc_exit_group(struct tgroup *group) {
    lock(&shm_lock);
    for (struct mq_queue *queue = mq_queues; queue != NULL; queue = queue->next)
        mq_forget_notify(queue, group);
    bool changed = false;
    for (struct sem_undo **link = &sem_undos; *link != NULL;) {
        struct sem_undo *undo = *link;
        if (undo->group != group) {
            link = &undo->next;
            continue;
        }
        struct sem_set *set = (struct sem_set *) ipc_find_id(&sem_table, undo->semid);
        for (int i = 0; set != NULL && i < undo->nsems; i++) {
            if (undo->adjust[i] == 0)
                continue;
            struct sem *sem = &set->sems[i];
            int value = sem->value + undo->adjust[i];
            sem->value = value < 0 ? 0 : value > SEMVMX ? SEMVMX : value;
            sem->pid = group->leader->pid;
            set->op_time = ipc_time();
            changed = true;
        }
        *link = undo->next;
        free(undo);
    }
    if (changed)
        notify(&sem_cond);
    unlock(&shm_lock);
}

// --- Shared memory ---

struct guest_shmid_ds {
    struct guest_ipc_perm shm_perm;
    uint64_t shm_segsz;
    int64_t shm_atime;
    int64_t shm_dtime;
    int64_t shm_ctime;
    int32_t shm_cpid;
    int32_t shm_lpid;
    uint64_t shm_nattch;
    uint64_t pad1;
    uint64_t pad2;
};

struct guest_shminfo {
    uint64_t shmmax, shmmin, shmmni, shmseg, shmall, pad[4];
};
struct guest_shm_info {
    int32_t used_ids;
    uint64_t shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
};

// Frees a removed segment once nothing has it attached.
static void shm_maybe_free(struct shm_segment *seg) {
    if (!seg->ipc.removed || seg->attached != 0)
        return;
    ipc_remove(&shm_table, &seg->ipc);
    close(seg->fd);
    free(seg);
}

static void shm_detached(struct shm_segment *seg);

// Whether the page belongs to the attachment still (mem->lock is held).
static bool shm_page_is_of(struct shm_attach *attach, uint64_t serial, page_t page) {
    struct pt_entry *entry = mem_pt(current->mem, page);
    return entry != NULL && entry->data == attach->data && entry->data->shm_serial == serial;
}

// Ends the attachments of this process that munmap, or a mapping in their
// place, has taken the last page of.
static void shm_forget_unmapped(void) {
    read_wrlock(&current->mem->lock);
    lock(&shm_lock);
    for (struct shm_attach **link = &shm_attaches; *link != NULL;) {
        struct shm_attach *attach = *link;
        page_t page = PAGE(attach->addr), end = page + attach->pages;
        if (attach->mm == current->mm)
            while (page < end && !shm_page_is_of(attach, attach->segment->serial, page))
                page++;
        if (page < end) {
            link = &attach->next;
            continue;
        }
        *link = attach->next;
        shm_detached(attach->segment);
        free(attach);
    }
    unlock(&shm_lock);
    read_wrunlock(&current->mem->lock);
}

static void shm_detached(struct shm_segment *seg) {
    seg->attached--;
    seg->detach_time = ipc_time();
    if (current != NULL)
        seg->last_pid = current->tgid;
    shm_maybe_free(seg);
}

int_t sys_shmget(int_t key, size_t size, int_t shmflg) {
    STRACE("shmget(%#x, %#zx, %#x)", key, size, shmflg);
    lock(&shm_lock);
    struct ipc_object *obj;
    int res = ipc_get(&shm_table, key, shmflg, &obj);
    if (res == 0 && obj != NULL) {
        if (size > ((struct shm_segment *) obj)->size)
            res = _EINVAL;
        else
            res = ipc_allowed(obj, shmflg) ? obj->id : _EACCES;
    } else if (res == 0 && (size == 0 || size > IPC_SHMMAX)) {
        res = _EINVAL;
    } else if (res == 0 && (shmflg & SHM_HUGETLB_)) {
        res = _ENOMEM; // no huge pages
    } else if (res == 0 && size > (size_t) INT64_MAX - PAGE_SIZE) {
        res = _ENOMEM;
    } else if (res == 0) {
        static uint64_t serial = 0;
        pages_t pages = PAGE_ROUND_UP(size);
        int fd = platform_create_shared_memory_fd((size_t) pages << PAGE_BITS);
        struct shm_segment *seg = fd < 0 ? NULL : calloc(1, sizeof(*seg));
        if (fd < 0)
            res = errno_map();
        else if (seg == NULL)
            res = _ENOMEM;
        else
            res = ipc_add(&shm_table, &seg->ipc, key, shmflg);
        if (res == 0) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            seg->size = size;
            seg->pages = pages;
            seg->fd = fd;
            seg->serial = ++serial;
            seg->creator = current->tgid;
            seg->change_time = ipc_time();
            res = seg->ipc.id;
        } else {
            free(seg);
            if (fd >= 0)
                close(fd);
        }
    }
    unlock(&shm_lock);
    return res;
}

static int shm_info(int_t cmd, addr_t buf_addr) {
    lock(&shm_lock);
    int highest = ipc_highest_index(&shm_table);
    struct guest_shm_info used = {.used_ids = shm_table.count};
    for (struct ipc_object *obj = shm_table.objects; obj != NULL; obj = obj->next)
        used.shm_tot += ((struct shm_segment *) obj)->pages;
    used.shm_rss = used.shm_tot;
    unlock(&shm_lock);
    if (cmd == SHM_INFO_)
        return user_put(buf_addr, used) ? _EFAULT : highest;
    struct guest_shminfo limits = {.shmmax = IPC_SHMMAX, .shmmin = 1, .shmmni = ipc_shmmni, .shmseg = ipc_shmmni, .shmall = IPC_SHMMAX};
    return user_put(buf_addr, limits) ? _EFAULT : highest;
}

int_t sys_shmctl(int_t shmid, int_t cmd, addr_t buf_addr) {
    STRACE("shmctl(%d, %d, %#llx)", shmid, cmd, (unsigned long long) buf_addr);
    if (shmid < 0 || cmd < 0)
        return _EINVAL;
    int res = 0;
    struct ipc_object *obj;
    struct guest_shmid_ds ds = {0};
    shm_forget_unmapped();
    switch (cmd) {
        case IPC_INFO_:
        case SHM_INFO_:
            return shm_info(cmd, buf_addr);

        case IPC_STAT_:
        case SHM_STAT_:
        case SHM_STAT_ANY_:
            lock(&shm_lock);
            res = ipc_stat_find(&shm_table, shmid, cmd != IPC_STAT_, cmd == SHM_STAT_ANY_, &obj);
            if (res >= 0) {
                struct shm_segment *seg = (struct shm_segment *) obj;
                ds = (struct guest_shmid_ds) {
                    .shm_perm = ipc_perm(obj),
                    .shm_segsz = seg->size,
                    .shm_atime = seg->attach_time,
                    .shm_dtime = seg->detach_time,
                    .shm_ctime = seg->change_time,
                    .shm_cpid = seg->creator,
                    .shm_lpid = seg->last_pid,
                    .shm_nattch = seg->attached,
                };
            }
            unlock(&shm_lock);
            if (res >= 0 && user_put(buf_addr, ds))
                return _EFAULT;
            return res;

        case IPC_SET_:
            if (user_get(buf_addr, ds))
                return _EFAULT;
            // fallthrough
        case IPC_RMID_:
        case SHM_LOCK_:
        case SHM_UNLOCK_:
            lock(&shm_lock);
            obj = ipc_find_id(&shm_table, shmid);
            if (obj == NULL) {
                res = _EINVAL;
            } else if (!ipc_owned(obj)) {
                res = _EPERM;
            } else {
                struct shm_segment *seg = (struct shm_segment *) obj;
                if (cmd == IPC_SET_) {
                    ipc_set_perm(obj, &ds.shm_perm);
                    seg->change_time = ipc_time();
                } else if (cmd == SHM_LOCK_) {
                    obj->mode |= SHM_LOCKED_; // nothing is ever paged out
                } else if (cmd == SHM_UNLOCK_) {
                    obj->mode &= ~SHM_LOCKED_;
                } else {
                    // It goes with its last attachment.
                    obj->removed = true;
                    obj->key = IPC_PRIVATE_;
                    obj->mode |= SHM_DEST_;
                    shm_maybe_free(seg);
                }
            }
            unlock(&shm_lock);
            return res;
    }
    return _EINVAL;
}

addr_t sys_shmat(int_t shmid, addr_t shmaddr, int_t shmflg) {
    STRACE("shmat(%d, %#llx, %#x)", shmid, (unsigned long long) shmaddr, shmflg);
    if (shmid < 0)
        return _EINVAL;
    if (shmaddr != 0) {
        if (PGOFFSET(shmaddr) != 0) {
            if (!(shmflg & SHM_RND_))
                return _EINVAL;
            shmaddr = BYTES_ROUND_DOWN(shmaddr);
            if (shmaddr == 0 && (shmflg & SHM_REMAP_))
                return _EINVAL;
        }
    } else if (shmflg & SHM_REMAP_) {
        return _EINVAL;
    }

    struct shm_attach *attach = calloc(1, sizeof(*attach));
    if (attach == NULL)
        return _ENOMEM;
    shm_forget_unmapped();
    // The attachment is counted first, so that the segment stays while it is
    // mapped, which is not done under shm_lock.
    lock(&shm_lock);
    struct shm_segment *seg = (struct shm_segment *) ipc_find_id(&shm_table, shmid);
    int err = 0;
    if (seg == NULL)
        err = _EINVAL;
    else if (!ipc_allowed(&seg->ipc, shmflg & SHM_RDONLY_ ? 0444 : 0666))
        err = _EACCES;
    else
        seg->attached++;
    unlock(&shm_lock);
    if (err < 0) {
        free(attach);
        return err;
    }

    pages_t pages = seg->pages;
    size_t map_size = (size_t) pages << PAGE_BITS;
    int host_prot = PROT_READ;
    unsigned guest_prot = P_READ | P_SHARED;
    if (!(shmflg & SHM_RDONLY_)) {
        host_prot |= PROT_WRITE;
        guest_prot |= P_WRITE;
    } else {
        guest_prot |= P_NEVER_WRITE; // nor by mprotect
    }
    if (shmflg & SHM_EXEC_)
        guest_prot |= P_EXEC;

    page_t page = BAD_PAGE;
    void *host_map = mmap(NULL, map_size, host_prot, MAP_SHARED, seg->fd, 0);
    if (host_map == MAP_FAILED) {
        err = errno_map();
    } else {
        write_wrlock(&current->mem->lock);
        if (shmaddr == 0) {
            page = pt_find_hole(current->mem, pages);
            if (page == BAD_PAGE)
                err = _ENOMEM;
        } else {
            page = PAGE(shmaddr);
            if (page < MMAP_MIN_PAGE)
                err = superuser() ? 0 : _EPERM;
            if (err == 0 && (page >= MEM_PAGES || pages > MEM_PAGES - page))
                err = _EINVAL;
            if (err == 0 && !(shmflg & SHM_REMAP_) && !pt_is_hole(current->mem, page, pages))
                err = _EINVAL;
        }
        if (err == 0)
            err = pt_map(current->mem, page, pages, host_map, 0, guest_prot);
        if (err == 0) {
            attach->data = mem_pt(current->mem, page)->data;
            mem_pt(current->mem, page)->data->shm_serial = seg->serial;
        }
        write_wrunlock(&current->mem->lock);
        if (err < 0)
            munmap(host_map, map_size);
    }

    lock(&shm_lock);
    if (err < 0) {
        seg->attached--;
        shm_maybe_free(seg);
        free(attach);
    } else {
        attach->mm = current->mm;
        attach->addr = page << PAGE_BITS;
        attach->pages = pages;
        attach->segment = seg;
        attach->next = shm_attaches;
        shm_attaches = attach;
        seg->attach_time = ipc_time();
        seg->last_pid = current->tgid;
    }
    unlock(&shm_lock);
    if (err == 0 && (shmflg & SHM_REMAP_))
        shm_forget_unmapped();
    return err < 0 ? (addr_t) (int64_t) err : page << PAGE_BITS;
}

int_t sys_shmdt(addr_t shmaddr) {
    STRACE("shmdt(%#llx)", (unsigned long long) shmaddr);
    if (PGOFFSET(shmaddr) != 0)
        return _EINVAL;

    shm_forget_unmapped();
    lock(&shm_lock);
    struct shm_attach **link = &shm_attaches;
    while (*link != NULL && !((*link)->mm == current->mm && (*link)->addr == shmaddr))
        link = &(*link)->next;
    struct shm_attach *attach = *link;
    if (attach == NULL) {
        unlock(&shm_lock);
        return _EINVAL;
    }
    *link = attach->next;
    uint64_t serial = attach->segment->serial;
    shm_detached(attach->segment);
    unlock(&shm_lock);

    // The mapped pages keep the memory itself, also of a segment just freed.
    // Only the pages that still are the segment's: some may have been
    // unmapped or mapped over since.
    write_wrlock(&current->mem->lock);
    page_t start = PAGE(shmaddr);
    for (page_t page = start; page < start + attach->pages; page++) {
        if (shm_page_is_of(attach, serial, page))
            pt_unmap_always(current->mem, page, 1);
    }
    write_wrunlock(&current->mem->lock);

    free(attach);
    return 0;
}

void ipc_copy_mm(struct mm *from, struct mm *to) {
    lock(&shm_lock);
    for (struct shm_attach *attach = shm_attaches; attach != NULL; attach = attach->next) {
        if (attach->mm != from)
            continue;
        struct shm_attach *copy = malloc(sizeof(*copy));
        if (copy == NULL)
            break; // the child cannot shmdt it; its memory is there
        *copy = *attach;
        copy->mm = to;
        copy->next = shm_attaches; // before the one looked at
        shm_attaches = copy;
        copy->segment->attached++;
    }
    unlock(&shm_lock);
}

void ipc_release_mm(struct mm *mm) {
    lock(&shm_lock);
    for (struct shm_attach **link = &shm_attaches; *link != NULL;) {
        struct shm_attach *attach = *link;
        if (attach->mm != mm) {
            link = &attach->next;
            continue;
        }
        *link = attach->next;
        shm_detached(attach->segment);
        free(attach);
    }
    unlock(&shm_lock);
}

int_t sys_ipc(uint_t call, int_t first, int_t second, int_t third, addr_t ptr, int_t fifth) {
    STRACE("ipc(%u, %d, %d, %d, %#x, %d)", call, first, second, third, ptr, fifth);
    return _ENOSYS;
}

// --- /proc/sysvipc: what ipcs reads ---

int ipc_show_msg(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n");
    lock(&shm_lock);
    for (struct ipc_object *obj = msg_table.objects; obj != NULL; obj = obj->next) {
        struct msg_queue *q = (struct msg_queue *) obj;
        if (obj->removed)
            continue;
        proc_printf(buf, "%10d %10d  %4o  %10llu %10llu %5d %5d %5u %5u %5u %5u %10lld %10lld %10lld\n",
                obj->key, obj->id, obj->mode, (unsigned long long) q->bytes, (unsigned long long) q->count,
                q->send_pid, q->receive_pid, obj->uid, obj->gid, obj->cuid, obj->cgid,
                (long long) q->send_time, (long long) q->receive_time, (long long) q->change_time);
    }
    unlock(&shm_lock);
    return 0;
}

int ipc_show_sem(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
    lock(&shm_lock);
    for (struct ipc_object *obj = sem_table.objects; obj != NULL; obj = obj->next) {
        struct sem_set *set = (struct sem_set *) obj;
        if (obj->removed)
            continue;
        proc_printf(buf, "%10d %10d  %4o %10d %5u %5u %5u %5u %10lld %10lld\n",
                obj->key, obj->id, obj->mode, set->nsems, obj->uid, obj->gid, obj->cuid, obj->cgid,
                (long long) set->op_time, (long long) set->change_time);
    }
    unlock(&shm_lock);
    return 0;
}

int ipc_show_shm(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n");
    lock(&shm_lock);
    for (struct ipc_object *obj = shm_table.objects; obj != NULL; obj = obj->next) {
        struct shm_segment *seg = (struct shm_segment *) obj;
        proc_printf(buf, "%10d %10d  %4o %21llu %5d %5d  %5llu %5u %5u %5u %5u %10lld %10lld %10lld %21llu %21llu\n",
                obj->key, obj->id, obj->mode, (unsigned long long) seg->size, seg->creator, seg->last_pid,
                (unsigned long long) seg->attached, obj->uid, obj->gid, obj->cuid, obj->cgid,
                (long long) seg->attach_time, (long long) seg->detach_time, (long long) seg->change_time,
                (unsigned long long) seg->pages << PAGE_BITS, 0ull);
    }
    unlock(&shm_lock);
    return 0;
}
