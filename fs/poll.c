#include "kernel/task.h"
#include <string.h>
#include <poll.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <sched.h>
#include <errno.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "misc.h"
#include "util/list.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/real.h"
#include "fs/sock.h"

#include "fs/sockrestart.h"
#include "fs/pipe.h"
#include "fs/tty.h"
#include "kernel/signal.h"

#if defined(__linux__)
#include <sys/epoll.h>
#define HAVE_EPOLL 1
#elif defined(__APPLE__)
#include <sys/event.h>
#define HAVE_KQUEUE 1
#endif

static int real_poll_init(struct real_poll *real);
static void real_poll_close(struct real_poll *real);
struct real_poll_event {
#if HAVE_EPOLL
    struct epoll_event real;
#elif HAVE_KQUEUE
    struct kevent real;
#endif
};
static void *rpe_data(struct real_poll_event *rpe);
static void rpe_set_data(struct real_poll_event *rpe, void *data);
static int rpe_events(struct real_poll_event *rpe);
static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout);
static int real_poll_update(struct real_poll *real, int fd, int types, void *data);

/// Safe close that skips fds 0-2 (stdin/stdout/stderr).
/// iOS guards these descriptors — closing them triggers EXC_GUARD and kills the app.
/// The iSH kernel operates on host fds that should never be 0/1/2, but race
/// conditions during fd reuse can occasionally produce them.
static inline void safe_close(int fd) {
    if (fd > 2)
        close(fd);
}

static void async_note_locked(struct fd *fd, int events);
static void fd_async_reattach(struct fd *fd);

// lock order: fd, then poll

struct poll *poll_create_for_call(void) {
    struct poll *poll = malloc(sizeof(struct poll));
    if (poll == NULL)
        return ERR_PTR(_ENOMEM);
    *poll = (struct poll) {.real.fd = -1, .notify_pipe = {-1, -1}, .for_call = true};
    list_init(&poll->poll_fds);
    list_init(&poll->pollfd_freelist);
    list_init(&poll->waiting);
    lock_init(&poll->lock);
    return poll;
}

struct poll *poll_create(void) {
    struct poll *poll = poll_create_for_call();
    if (IS_ERR(poll))
        return poll;
    poll->for_call = false;
    if (real_poll_init(&poll->real) < 0) {
        int saved = errno_map();
        free(poll);
        return ERR_PTR(saved);
    }
    return poll;
}

// A thread in poll_wait, on its stack.
struct poll_waiter {
    struct list link; // in poll->waiting, under poll->lock
    // Told of everything that asks for another look: by poll_notify_locked,
    // and for a signal by its sender, who finds it as the task's
    // waiting_cond. Its count of notifies is what counts; the condition only
    // ends the sleep of a thread that is in poll_sleep.
    cond_t told;
    lock_t *lock; // the task's waiting_cond_lock, which goes with told
};

static inline bool poll_fd_is_nested(struct fd *fd) {
    return fd->ops->poll == poll_nested_poll;
}

// The descriptor the host poller watches for fd. An epoll in another epoll is
// watched through its own host poller, which nests the same way.
static inline int poll_host_fd(struct fd *fd) {
    return poll_fd_is_nested(fd) ? fd->epollfd.poll->real.fd : fd->real_fd;
}

// No wake-up is lost between here and poll_wait, for these reasons:
//
// - Whatever makes a descriptor ready is done before poll_wakeup is called,
//   under a lock (or with an atomic) its poll operation uses, too. A waiter
//   looks at the members with poll->lock held. So a look either sees the
//   change, or was over before poll_wakeup got poll->lock, and then this
//   function comes after the look.
// - A waiter is on poll->waiting from before its first look to after its last,
//   and takes the number of notifies before each look. poll_sleep compares
//   that number again under the lock of the condition, which only the start of
//   the sleep gives up: a notify after the number was taken either changes the
//   comparison, or finds the thread asleep.
// - A waiter that sleeps in the host's poller has counted itself in
//   host_waiters with poll->lock held, without a gap since its look. A notify
//   after that leaves a byte in the pipe, which the host's poller reports for
//   as long as it is there: also to one that only then goes to sleep.
void poll_notify_locked(struct poll *poll) {
    struct poll_waiter *waiter;
    list_for_each_entry(&poll->waiting, waiter, link) {
        // Counted first, then the lock once around: a waiter that compared
        // before this is asleep when the broadcast comes. Sending it without
        // the lock lets the woken thread have it at once. The waiter cannot
        // leave meanwhile, as it needs poll->lock for that.
        __atomic_fetch_add(&waiter->told.notified, 1, __ATOMIC_SEQ_CST);
        lock(waiter->lock);
        unlock(waiter->lock);
        pthread_cond_broadcast(&waiter->told.cond);
    }
    if (poll->host_waiters == 0 || poll->notified)
        return;
    ssize_t written;
    do {
        written = write(poll->notify_pipe[1], "", 1);
    } while (written < 0 && errno == EINTR);
    // One byte is enough until it is read.
    poll->notified = true;
}

static inline bool poll_fd_is_real(struct poll_fd *pollfd) {
    // poll/select accept regular files and directories as immediately ready,
    // but the host epoll backend rejects their registration with EPERM. Keep
    // them in the userspace readiness scan instead. Guest epoll_ctl has its
    // own explicit regular-file/directory rejection and remains unchanged.
    if (pollfd->always_ready)
        return false;
    if (poll_fd_is_nested(pollfd->fd))
        return true;
    mode_t_ type = pollfd->fd->type;
    return pollfd->fd->ops->poll == realfs_poll && type != S_IFREG && type != S_IFDIR;
}

// Host fds that the host poller cannot watch even though the guest fd type
// does not say so: host stdio handed to the guest (an adhoc fd whose type is
// not set) or a host device reached through realfs. On Linux, files without a
// poll operation (regular files, directories, /dev/null, /dev/zero, ...) are
// ready for reading and writing in poll/select, and epoll_ctl ADD refuses them
// with EPERM. Linux hosts report this through epoll's own EPERM (checked at
// registration). Darwin kqueue registration uses EV_RECEIPT and so never fails,
// and Darwin poll() reports POLLNVAL for most non-tty devices, so classify by
// type there to give the guest the same results.
static bool host_fd_unpollable_by_type(int real_fd) {
    struct stat st;
    if (fstat(real_fd, &st) < 0)
        return false;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))
        return true;
#if !HAVE_EPOLL
    if (S_ISCHR(st.st_mode) && !isatty(real_fd))
        return true;
#endif
    return false;
}

// does not do its own locking
// Match on the (struct fd, guest fd number) pair — see fd_no in fs/poll.h.
static struct poll_fd *poll_find_fd(struct poll *poll, struct fd *fd, int fd_no) {
    struct poll_fd *poll_fd, *tmp;
    list_for_each_entry_safe(&poll->poll_fds, poll_fd, tmp, fds) {
        if (poll_fd->fd == fd && poll_fd->fd_no == fd_no)
            return poll_fd;
    }
    return NULL;
}

static int poll_real_types(struct poll *poll, struct fd *fd) {
    int types = 0;
    struct poll_fd *pf;
    list_for_each_entry(&poll->poll_fds, pf, fds)
        if (pf->fd == fd && !pf->oneshot_fired)
            types |= pf->types;
    return types & ~POLL_ONESHOT;
}

// Recompute the host (real) registration for `fd` in this poll as the UNION
// of the event types of every registration referring to it. Several guest
// registrations (different fd numbers, same description after dup) share one
// host registration, since the host backend is keyed by real_fd. Passing 0
// types deletes the host registration. poll->lock must be held.
static int poll_real_refresh(struct poll *poll, struct fd *fd) {
    int types = 0;
    bool armed = false;
    struct poll_fd *pf, *first = NULL;
    list_for_each_entry(&poll->poll_fds, pf, fds) {
        if (pf->fd == fd) {
            if (first == NULL)
                first = pf;
            if (!pf->oneshot_fired) {
                types |= pf->types;
                armed = true;
            }
        }
    }
    // Linux reports POLLERR and POLLHUP whether or not they were requested,
    // so an armed registration always watches them, even one with no events
    // at all (poll {fd, 0}, epoll_ctl ADD with events 0). Without this the
    // empty union read as "delete" and the guest got the host's ENOENT.
    if (armed)
        types |= POLL_ERR | POLL_HUP;
#if HAVE_KQUEUE
    if (armed && poll->tells_arrivals)
        types |= POLL_EDGETRIGGERED;
#endif
    if (poll->real.fd == -1) {
        if (types == 0)
            return 0;
        if (real_poll_init(&poll->real) < 0)
            return -1;
    }
    return real_poll_update(&poll->real, poll_host_fd(fd), types, first);
}

// See comment on pollfd_freelist for context
static void poll_fd_free(struct poll_fd *poll_fd) {
    struct poll *poll = poll_fd->poll;
    memset(poll_fd, 0xba, sizeof(*poll_fd));
    poll_fd->poll = NULL; // used to mark it as free
    list_add(&poll->pollfd_freelist, &poll_fd->fds);
}

bool poll_has_fd(struct poll *poll, struct fd *fd, int fd_no) {
    // OpenMinis/ish-arm64 7710898f: membership traversal must serialize
    // with deletion. This does not itself retain the caller's fd objects.
    lock(&poll->lock);
    bool found = poll_find_fd(poll, fd, fd_no) != NULL;
    unlock(&poll->lock);
    return found;
}

// The other names of POLL_READ and POLL_WRITE. Linux's files report them
// together, so whoever asks for one of these alone waits for the plain one.
static int poll_also(struct fd *fd, int types) {
    if (fd->ops->poll_plain)
        return 0;
    bool band = fd->ops == &socket_fdops &&
        (fd->socket.domain == AF_LOCAL_ || (fd->socket.type & 0xf) != SOCK_STREAM_);
    return (types & POLL_READ ? POLL_RDNORM : 0) |
        (types & POLL_WRITE ? POLL_WRNORM | (band ? POLL_WRBAND : 0) : 0);
}
static void poll_set_types(struct poll_fd *poll_fd, int types) {
    poll_fd->asked = poll_fd->types = types;
    if (types & poll_also(poll_fd->fd, POLL_READ))
        poll_fd->types |= POLL_READ;
    if (types & poll_also(poll_fd->fd, POLL_WRITE))
        poll_fd->types |= POLL_WRITE;
}
// What to tell the program of these.
static int poll_told_types(struct poll_fd *poll_fd, int types) {
    return (types | poll_also(poll_fd->fd, types)) & (poll_fd->asked | POLL_ERR | POLL_HUP);
}

int poll_add_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info) {
    return poll_add_fd_flags(poll, fd, fd_no, types, info, 0);
}

int poll_add_fd_flags(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info, int flags) {
    int err;
    lock(&fd->poll_lock);
    lock(&poll->lock);

    if (poll_find_fd(poll, fd, fd_no)) { err = _EEXIST; goto out; }
    struct poll_fd *poll_fd;
    // A sleeping waiter may still hold a returned backend pointer. Reusing
    // its retired storage before all waiters leave would turn stale events
    // into events for an unrelated new registration (ABA).
    if (!poll->waiters && !list_empty(&poll->pollfd_freelist)) {
        poll_fd = list_first_entry(&poll->pollfd_freelist, struct poll_fd, fds);
        list_remove(&poll_fd->fds);
    } else {
        poll_fd = malloc(sizeof(struct poll_fd));
        if (poll_fd == NULL) {
            err = _ENOMEM;
            goto out;
        }
    }
    poll_fd->fd = fd;
    poll_fd->fd_no = fd_no;
    poll_fd->poll = poll;
    poll_set_types(poll_fd, types);
    poll_fd->info = info;
    poll_fd->triggered_types = 0;
    poll_fd->oneshot_fired = false;
    poll_fd->always_ready = false;
#if HAVE_KQUEUE
    poll_fd->arrivals = 0;
#endif

    // Link first, then refresh the (shared) host registration to the union of
    // all registrations of this description in this poll.
    list_add(&fd->poll_fds, &poll_fd->polls);
    list_add(&poll->poll_fds, &poll_fd->fds);

    // Linux poll/select treat a file without a poll operation as ready for
    // reading and writing (procfs and tmpfs files here have none; without
    // this they were never ready and a shell `read` from /proc waited for
    // the whole timeout).
    if (fd->ops->poll == NULL && flags & POLL_ADD_ALLOW_UNPOLLABLE)
        poll_fd->always_ready = true;

    if (poll_fd_is_real(poll_fd)) {
        bool unpollable = !poll_fd_is_nested(fd) && host_fd_unpollable_by_type(fd->real_fd);
        if (!unpollable) {
            err = poll_real_refresh(poll, fd);
            if (err < 0) {
                if (errno != EPERM) {
                    err = errno_map();
                    goto unlink;
                }
                unpollable = true;
            }
        }
        if (unpollable) {
            if (!(flags & POLL_ADD_ALLOW_UNPOLLABLE)) {
                err = _EPERM;
                goto unlink;
            }
            poll_fd->always_ready = true;
        }
    }

    // It may be ready already, which no host event tells a waiter.
    poll_notify_locked(poll);
    err = 0;
    goto out;
unlink:
    list_remove(&poll_fd->polls);
    list_remove(&poll_fd->fds);
    poll_fd_free(poll_fd);
    goto out;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

int poll_del_fd(struct poll *poll, struct fd *fd, int fd_no) {
    int err;
    lock(&fd->poll_lock);
    lock(&poll->lock);
    struct poll_fd *poll_fd = poll_find_fd(poll, fd, fd_no);
    if (poll_fd == NULL) {
        err = _ENOENT;
        goto out;
    }

    bool is_real = poll_fd_is_real(poll_fd);
    list_remove(&poll_fd->polls);
    list_remove(&poll_fd->fds);
    poll_fd_free(poll_fd);

    // Refresh (or delete, if this was the last registration) the shared host
    // registration to the union of the remaining registrations.
    if (is_real) {
        err = poll_real_refresh(poll, fd);
        if (err < 0) {
            err = errno_map();
            goto out;
        }
    }

    err = 0;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

#if HAVE_KQUEUE
static void poll_tell_arrivals(struct fd *fd);
#endif

int poll_mod_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info) {
    int err;
#if HAVE_KQUEUE
    // Not when it is no member: then it may be the set itself, or above it.
    if (types & POLL_EDGETRIGGERED && poll_fd_is_nested(fd) && poll_has_fd(poll, fd, fd_no))
        poll_tell_arrivals(fd);
#endif
    lock(&fd->poll_lock);
    lock(&poll->lock);
    struct poll_fd *poll_fd = poll_find_fd(poll, fd, fd_no);
    if (poll_fd == NULL) {
        err = _ENOENT;
        goto out;
    }

    if (poll_fd->types & POLL_EXCLUSIVE) {
        err = _EINVAL;
        goto out;
    }

    int old_types = poll_fd_is_real(poll_fd) ? poll_real_types(poll, fd) : 0;
    poll_set_types(poll_fd, types);
    poll_fd->info = info;
    poll_fd->triggered_types = 0; // MOD re-arms even an already-ready ET fd
    poll_fd->oneshot_fired = false; // EPOLL_CTL_MOD re-arms a fired oneshot

    if (poll_fd_is_real(poll_fd) && old_types != poll_real_types(poll, fd)) {
        err = poll_real_refresh(poll, fd);
        if (err < 0) {
            err = errno_map();
            goto out;
        }
    }

    // MOD re-arms the userspace readiness state even when the shared host
    // union is unchanged. Wake a waiter already past its readiness scan via
    // the notify pipe, NOT a host MOD (which would duplicate a ready dup's
    // edge). Notifying every successful MOD also covers emulated fds.
    poll_notify_locked(poll);

    err = 0;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

void poll_cleanup_fd(struct fd *fd) {
    lock(&fd->poll_lock);
    struct poll_fd *poll_fd, *tmp;
    list_for_each_entry_safe(&fd->poll_fds, poll_fd, tmp, polls) {
        lock(&poll_fd->poll->lock);
        if (poll_fd_is_real(poll_fd))
            real_poll_update(&poll_fd->poll->real, poll_host_fd(fd), 0, poll_fd);
        list_remove(&poll_fd->polls);
        list_remove(&poll_fd->fds);
        struct poll *poll = poll_fd->poll;
        poll_fd_free(poll_fd);
        unlock(&poll->lock);
    }
    unlock(&fd->poll_lock);
}

void poll_real_reattach(struct fd *fd) {
    lock(&fd->poll_lock);
    struct poll_fd *poll_fd;
    list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
        if (!poll_fd_is_real(poll_fd))
            continue;
        lock(&poll_fd->poll->lock);
        poll_real_refresh(poll_fd->poll, fd);
        unlock(&poll_fd->poll->lock);
    }
    unlock(&fd->poll_lock);
    fd_async_reattach(fd);
}

void poll_wakeup(struct fd *fd, int events) {
    struct poll_fd *poll_fd;
    lock(&fd->poll_lock);
    if (fd->async != NULL)
        async_note_locked(fd, events);
    list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
        struct poll *poll = poll_fd->poll;
        lock(&poll->lock);
        if (poll_fd->oneshot_fired) {
            unlock(&poll->lock);
            continue;
        }
        // As on Linux, news of one kind that was asked for has the member
        // looked at again, and told with all it is ready for.
        if (poll_fd->types & POLL_EDGETRIGGERED && events & (poll_fd->types | POLL_ERR | POLL_HUP))
            poll_fd->triggered_types = 0;
        poll_notify_locked(poll);
        unlock(&poll->lock);
        // An epoll in another epoll became readable. fd->poll_lock keeps this
        // set, and so its descriptor, from being closed; the locks go from
        // the inner to the outer descriptor, and there are no circles.
        if (poll->owner != NULL && !list_empty(&poll->owner->poll_fds))
            poll_wakeup(poll->owner, POLL_READ);
    }
    unlock(&fd->poll_lock);
}

// A listener shut down for reading (fs/sock.c) as Linux reports it: a TCP
// one is a closed socket, POLLOUT and POLLHUP; a Unix one keeps listening
// with nothing left to accept, POLLIN, and POLLHUP after SHUT_RDWR. The host
// socket that replaced it says otherwise (Darwin: nothing at all).
static int poll_shut_listener_types(struct fd *fd) {
    if (fd->socket.domain != AF_LOCAL_)
        return POLL_WRITE | POLL_HUP;
    int types = POLL_READ;
    if (fd->socket.listen_shut == 2 + 1) // SHUT_RDWR
        types |= POLL_HUP;
    return types;
}

// What a member is ready for, of what it was registered with, less the edges
// already told. poll->lock is held.
static int poll_fd_ready_types(struct poll_fd *poll_fd) {
    if (poll_fd->oneshot_fired)
        return 0;
    struct fd *fd = poll_fd->fd;
    int types = 0;
    if (poll_fd->always_ready)
        types = POLL_READ | POLL_WRITE;
    else if (fd->ops == &socket_fdops && fd->socket.listen_shut)
        types = poll_shut_listener_types(fd);
    // Cut off when net.listen was switched off (fs/sock.c): its calls fail
    // at once, as for a socket with an error pending.
    else if (fd->ops == &socket_fdops && __atomic_load_n(&fd->socket.net_revoked, __ATOMIC_ACQUIRE))
        types = POLL_READ | POLL_WRITE | POLL_ERR | POLL_HUP;
    else if (fd->ops->poll)
        types = fd->ops->poll(fd);
    // The host's poll() of a Mac never tells of an urgent byte.
    if (poll_fd->types & POLL_PRI && fd->ops == &socket_fdops && sock_urgent(fd))
        types |= POLL_PRI;
    // Told that there is no room: room is news again, as on Linux.
    if (poll_fd->types & POLL_WRITE && !(types & POLL_WRITE) && fd->ops == &socket_fdops)
        atomic_store_explicit(&fd->async_full, true, memory_order_relaxed);
    types &= poll_fd->types | POLL_HUP | POLL_ERR;
#if HAVE_KQUEUE
    if (poll_fd->types & POLL_EDGETRIGGERED && poll_fd_is_nested(fd)) {
        unsigned arrivals = atomic_load(&fd->epollfd.poll->arrivals);
        if (arrivals != poll_fd->arrivals)
            poll_fd->triggered_types = 0;
        poll_fd->arrivals = arrivals;
    }
#endif
    if (poll_fd->types & POLL_EDGETRIGGERED)
        types &= ~poll_fd->triggered_types;
    return types;
}

// Host events are new edges for every member they are about: one host
// registration stands for all guest registrations of a description. poll->lock
// is held.
static void poll_take_edges(struct poll *poll, struct real_poll_event *events, int count) {
    for (int i = 0; i < count; i++) {
        struct poll_fd *triggered = rpe_data(&events[i]);
        if (triggered == NULL || triggered->poll != poll)
            continue;
        struct poll_fd *member;
        list_for_each_entry(&poll->poll_fds, member, fds) {
            if (member->fd != triggered->fd || member->oneshot_fired ||
                    !(member->types & POLL_EDGETRIGGERED))
                continue;
            int types = rpe_events(&events[i]);
            // A kqueue has an event for each kind. Linux tells of all that is
            // ready with any of them. Not for room alone: here that is an
            // event for all that the other side takes, there only after there
            // was none. Nor for POLL_ERR, which comes with all that arrives.
            if (types & ~(POLL_WRITE | POLL_ERR) & (member->types | POLL_HUP))
                member->triggered_types = 0;
            else
                member->triggered_types &= ~types;
        }
    }
}

static int poll_any_ready(struct poll *poll) {
    struct poll_fd *member;
    list_for_each_entry(&poll->poll_fds, member, fds) {
        if (poll_fd_ready_types(member))
            return POLL_READ;
    }
    return 0;
}

int poll_nested_poll(struct fd *fd) {
    struct poll *poll = fd->epollfd.poll;
    lock(&poll->lock);
    // Nobody may be waiting on this set to collect the host's edges.
    unsigned edges = 0;
    struct poll_fd *member;
    list_for_each_entry(&poll->poll_fds, member, fds) {
        if (member->types & POLL_EDGETRIGGERED && poll_fd_is_real(member))
            edges++;
    }
    bool taken = false;
    while (edges > 0) {
        struct real_poll_event e[4];
        struct timespec now = {0};
        int count = real_poll_wait(&poll->real, e, 4, &now);
        if (count <= 0)
            break;
        poll_take_edges(poll, e, count);
        taken = true;
        edges -= edges < 4 ? edges : 4;
    }
#if HAVE_KQUEUE
    // Each can have an event of three kinds.
    for (int left = poll->tells_arrivals ? 3 * list_size(&poll->poll_fds) + 1 : 0; left > 0; left -= 4) {
        struct real_poll_event e[4];
        struct timespec now = {0};
        int count = real_poll_wait(&poll->real, e, 4, &now);
        if (count <= 0)
            break;
        poll_take_edges(poll, e, count);
        atomic_fetch_add(&poll->arrivals, 1);
        taken = true;
        if (count < 4)
            break;
    }
#endif
    // A waiter of this set may have slept through an edge taken here.
    if (taken)
        poll_notify_locked(poll);
    int types = poll_any_ready(poll);
#if HAVE_KQUEUE
    // A kqueue tells the one it is in of an event only when it had none, and
    // it keeps one that is over until somebody asks. So it has to be asked
    // now, or the outer set would not hear of the next event.
    if (types == 0 && !poll->tells_arrivals) {
        struct real_poll_event e[4];
        struct timespec now = {0};
        int count = real_poll_wait(&poll->real, e, 4, &now);
        if (count > 0) {
            // It has just come.
            poll_take_edges(poll, e, count);
            poll_notify_locked(poll);
            types = poll_any_ready(poll);
        }
    }
#endif
    unlock(&poll->lock);
    return types;
}

// Linux's limit (EP_MAX_NESTS): epolls in a chain.
#define NEST_MAX 5
// Held while an epoll goes into another, so that two at once cannot make a
// circle neither sees.
static lock_t nest_lock = LOCK_INITIALIZER;

// How many epolls the longest chain from fd down has; more than NEST_MAX when
// target is among them.
static int nest_depth_below(struct fd *fd, struct poll *target, int above) {
    struct poll *poll = fd->epollfd.poll;
    if (poll == target || above >= NEST_MAX)
        return NEST_MAX + 1;
    int most = 0;
    lock(&poll->lock);
    struct poll_fd *member;
    list_for_each_entry(&poll->poll_fds, member, fds) {
        if (!poll_fd_is_nested(member->fd))
            continue;
        int depth = nest_depth_below(member->fd, target, above + 1);
        if (depth > most)
            most = depth;
    }
    unlock(&poll->lock);
    return most + 1;
}

static int nest_depth_above(struct fd *fd) {
    int most = 0;
    lock(&fd->poll_lock);
    struct poll_fd *member;
    list_for_each_entry(&fd->poll_fds, member, polls) {
        if (member->poll->owner == NULL)
            continue;
        int depth = nest_depth_above(member->poll->owner);
        if (depth > most)
            most = depth;
    }
    unlock(&fd->poll_lock);
    return most + 1;
}

#if HAVE_KQUEUE
// Prepares an epoll for being a member with EPOLLET, which has to be told of
// everything that arrives in it. The kqueue under it tells of the first only:
// after that it has an event, and keeps it when the data is read, until
// somebody asks. What arrived between the reading and the next look was no
// news to anyone, and the waiter slept on.
//
// So its members are watched for arrivals. Each look takes those from the
// kqueue (poll_nested_poll, or a waiter of the epoll itself), which leaves it
// empty for the next, and counts them for the epolls it is in. Its own
// waiters do not need more: they look at the members before they sleep.
static void poll_tell_arrivals(struct fd *fd) {
    struct poll *poll = fd->epollfd.poll;
    lock(&poll->lock);
    if (!poll->tells_arrivals) {
        poll->tells_arrivals = true;
        struct poll_fd *member;
        list_for_each_entry(&poll->poll_fds, member, fds) {
            if (!poll_fd_is_real(member))
                continue;
            if (poll_fd_is_nested(member->fd))
                poll_tell_arrivals(member->fd);
            // Made anew: a kqueue does not change the kind of a watch.
            real_poll_update(&poll->real, poll_host_fd(member->fd), 0, NULL);
            poll_real_refresh(poll, member->fd);
        }
    }
    unlock(&poll->lock);
}
#endif

int poll_add_nested(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info) {
    lock(&nest_lock);
    int err = _ELOOP;
    if (nest_depth_below(fd, poll, 0) + nest_depth_above(poll->owner) <= NEST_MAX) {
#if HAVE_KQUEUE
        if (types & POLL_EDGETRIGGERED || poll->tells_arrivals)
            poll_tell_arrivals(fd);
#endif
        err = poll_add_fd(poll, fd, fd_no, types, info);
    }
    unlock(&nest_lock);
    return err;
}

static uint64_t poll_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000000ULL + now.tv_nsec;
}

// Never take pids_lock while holding the poll lock: exit can close fds.
// The exit safety valve may orphan this thread and reap its group while a
// host wait or readiness callback runs. A pre-check alone cannot pin a group.
static int poll_task_status(bool *pending) {
    int res = 0;
    lock(&pids_lock);
    if (current->exiting || current->group == NULL) { res = _EINTR; goto out; }
    struct tgroup *group = current->group;
    if (group->doing_group_exit) { res = _EINTR; goto out; }
    if (pending) {
        *pending = false;
        if (current->sighand) {
            lock(&current->sighand->lock);
            *pending = task_signal_pending(current);
            unlock(&current->sighand->lock);
        }
    }
out:
    unlock(&pids_lock);
    return res;
}

static void poll_drain_locked(struct poll *poll) {
    char bytes[16];
    while (read(poll->notify_pipe[0], bytes, sizeof(bytes)) == sizeof(bytes))
        ;
    poll->notified = false;
}

// The set's pipe, for a thread about to sleep in the host's poller, and the
// thread counted as one that does. poll->lock held, since the last look at
// the members: whatever is in the pipe was told before that look.
static int poll_host_enter(struct poll *poll) {
    if (poll->notify_pipe[0] == -1) {
        int fresh[2] = {-1, -1};
        int *ends = poll->for_call ? current->futex_pipe : fresh;
        if (ends[0] == -1) {
            if (pipe(ends) < 0) {
                int saved = errno_map();
                ends[0] = ends[1] = -1;
                return saved;
            }
            fcntl(ends[0], F_SETFL, O_NONBLOCK);
            fcntl(ends[1], F_SETFL, O_NONBLOCK);
        }
        if (real_poll_update(&poll->real, ends[0], POLL_READ, NULL) < 0) {
            int saved = errno_map();
            safe_close(fresh[0]);
            safe_close(fresh[1]);
            return saved;
        }
        poll->notify_pipe[0] = ends[0];
        poll->notify_pipe[1] = ends[1];
        // A futex may have left something in it.
        poll->notified = poll->for_call;
    }
    if (poll->notified && poll->host_waiters == 0)
        poll_drain_locked(poll);
    poll->host_waiters++;
    return 0;
}

// An answer that comes within a few microseconds is there before a sleep has
// begun and ended, which takes the host longer than that. So a thread looks
// out for it before it sleeps, as long as that pays: after a look in vain the
// next waits go to sleep at once, at first one of them, then 2, 4 and at most
// 64. A thread whose waits are long so spends less than a fifth of a
// microsecond on each, and one that talks to a quick partner spends the time
// it would have needed to fall asleep and wake up.
#define SPIN_NS 10000
#define SPIN_SKIP_MAX 64
bool spin_for_notify(cond_t *cond, unsigned long seen) {
    static __thread unsigned skip, skip_next = 1;
    if (skip > 0) {
        skip--;
        return false;
    }
    uint64_t end = poll_now_ns() + SPIN_NS;
    do {
        for (int i = 0; i < 16; i++) {
            if (__atomic_load_n(&cond->notified, __ATOMIC_ACQUIRE) != seen) {
                skip_next = 1;
                return true;
            }
            spin_pause();
        }
    } while (poll_now_ns() < end);
    skip = skip_next;
    if (skip_next < SPIN_SKIP_MAX)
        skip_next *= 2;
    return false;
}

// Sleeps until the waiter is told of something since it had seen notifies, or
// for ns nanoseconds.
static void poll_sleep(struct poll_waiter *me, unsigned long seen, uint64_t ns) {
    uint64_t now = poll_now_ns(), end = now + ns;
    lock(me->lock);
    while (__atomic_load_n(&me->told.notified, __ATOMIC_SEQ_CST) == seen && now < end) {
#if HAVE_KQUEUE
        struct timespec left = {.tv_sec = (end - now) / 1000000000ULL, .tv_nsec = (end - now) % 1000000000ULL};
        pthread_cond_timedwait_relative_np(&me->told.cond, &me->lock->m, &left);
#else
        struct timespec until = {.tv_sec = end / 1000000000ULL, .tv_nsec = end % 1000000000ULL};
        pthread_cond_timedwait(&me->told.cond, &me->lock->m, &until);
#endif
        now = poll_now_ns();
    }
    unlock(me->lock);
}

// Whether anything asks the thread not to go to sleep in the host's poller.
static bool poll_interrupted(void) {
    struct tgroup *group = current->group;
    return current->exiting || group == NULL || group->doing_group_exit ||
        current->sockrestart.punt || task_signal_pending(current);
}

// real_poll_wait for a thread that sleeps. Who wants it to stop (a signal, the
// end of its process, a listener that was replaced) says so in the task and
// then sends SIGUSR1. One that comes before the host call has begun would not
// end it, and the thread slept with a signal pending until its next look. So
// from before the last check on, the handler of SIGUSR1 jumps out of here: one
// that was handled earlier is seen by the check.
//
// The jump may come when the host has already handed over events, which it
// will not tell again if they are edges. They are in the array, from its start.
static int real_poll_sleep(struct poll *poll, struct real_poll_event *events, int max, struct timespec *timeout) {
    static struct poll_fd untouched;
    for (int i = 0; i < max; i++)
        rpe_set_data(&events[i], &untouched);
    if (sigsetjmp(unwind_buf, 0) == 0) {
        should_unwind = true;
        atomic_signal_fence(memory_order_seq_cst);
        int count = -1;
        int error = EINTR;
        if (!poll_interrupted()) {
            count = real_poll_wait(&poll->real, events, max, timeout);
            error = errno;
        }
        atomic_signal_fence(memory_order_seq_cst);
        should_unwind = false;
        errno = error;
        return count;
    }
    // The handler was left with its signal blocked.
    sigset_t wake;
    sigemptyset(&wake);
    sigaddset(&wake, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &wake, NULL);
    int count = 0;
    while (count < max && rpe_data(&events[count]) != &untouched)
        count++;
    errno = EINTR;
    return count > 0 ? count : -1;
}

int poll_wait(struct poll *poll_, poll_callback_t callback, void *context, struct timespec *timeout) {
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000)
            return _EINVAL;
        uint64_t now = poll_now_ns();
        if ((uint64_t) timeout->tv_sec <= (UINT64_MAX - now - timeout->tv_nsec) / 1000000000ULL)
            deadline = now + (uint64_t) timeout->tv_sec * 1000000000ULL + timeout->tv_nsec;
    }

    struct poll_waiter me = {.lock = &current->waiting_cond_lock};
    cond_init(&me.told);
    // Before the first look for a signal. No poll operation waits on a
    // condition itself, so this stays until the end.
    lock(me.lock);
    current->waiting_cond = &me.told;
    unlock(me.lock);

    lock(&poll_->lock);
    poll_->waiters++;
    list_add_tail(&poll_->waiting, &me.link);

    int res = 0;
    unsigned spurious = 0;
    // Consume queued host edges BEFORE delivering the first readiness scan.
    // Otherwise the first queued edge survives that delivery and looks like a
    // second edge while the fd is still ready. Bound the harvest by a snapshot
    // of registrations (plus notify); level-ready/spurious wakes cannot spin.
    unsigned registrations = 1;
    bool harvesting = false, waited = false, have_real = false;
    bool have_own = false, spun = false;
    // Took what the host or the pipe had to tell, and has not found since
    // that there is nothing for anyone.
    bool took = false;
    struct poll_fd *member;
    list_for_each_entry(&poll_->poll_fds, member, fds) {
        registrations++;
        if (poll_fd_is_real(member)) {
            have_real = true;
            if (member->types & POLL_EDGETRIGGERED)
                harvesting = true;
        }
    }
    unsigned harvest_left = (registrations + 3) / 4;
    while (true) {
        bool signal_pending = false;
        unlock(&poll_->lock);
        unsigned long seen = __atomic_load_n(&me.told.notified, __ATOMIC_SEQ_CST);
        int task_status = poll_task_status(&signal_pending);
        lock(&poll_->lock);
        if (task_status) { res = task_status; break; }
        if (harvesting)
            goto wait_backend;
        // check if any fds are ready
        struct poll_fd *poll_fd, *tmp;
        struct poll_fd *last_told = NULL;
        // Members come and go while this thread sleeps.
        have_real = have_own = false;
        list_for_each_entry_safe(&poll_->poll_fds, poll_fd, tmp, fds) {
            struct fd *fd = poll_fd->fd;
            if (poll_fd_is_real(poll_fd))
                have_real = true;
            else
                have_own = true;
            int poll_types = poll_fd_ready_types(poll_fd);
            if (poll_types) {
                if (callback(context, poll_told_types(poll_fd, poll_types), poll_fd->info) != 1)
                    continue; // A full result buffer must not consume an edge.
                res++;
                last_told = poll_fd;

                // The real poll does not actually get the FDs set as oneshot.
                // But this loop is done while holding the lock, so only one
                // thread can get each oneshot event. This doesn't solve the
                // thundering herd problem at all, but at least the semantics
                // are right. I'll just leave that as a TODO.
                if (poll_fd->types & POLL_ONESHOT) {
                    // Disable in place; do NOT unlink. We hold only
                    // poll->lock here, but poll_fd->polls is walked by
                    // poll_wakeup under fd->poll_lock — unlinking/freeing
                    // raced it and crashed the tty input thread (SIGSEGV in
                    // poll_wakeup when bun registers stdin with
                    // EPOLLONESHOT). Linux semantics also keep a fired
                    // oneshot registered, disabled until EPOLL_CTL_MOD.
                    bool is_real = poll_fd_is_real(poll_fd);
                    int old_types = is_real ? poll_real_types(poll_, fd) : 0;
                    poll_fd->oneshot_fired = true;
                    if (is_real && old_types != poll_real_types(poll_, fd)) {
                        // Refresh the shared host registration to the union
                        // of the still-armed registrations. An unchanged
                        // union must NOT issue MOD: that queues a stale edge
                        // for still-ready, still-armed dup registrations.
                        poll_real_refresh(poll_, fd);
                    }
                }

                if (poll_fd->types & POLL_EDGETRIGGERED) {
                    poll_fd->triggered_types |= poll_types;
                }
            }
        }
        // The next scan starts after the last one told: with more ready than
        // asked for, each gets its turn.
        if (last_told != NULL) {
            list_remove(&poll_->poll_fds);
            list_add_after(&last_told->fds, &poll_->poll_fds);
        }
        if (res > 0)
            break;
        took = false;

        if (signal_pending) {
            res = _EINTR;
            break;
        }

        // Charge all elapsed time, including rejected events and retries.
        if (timeout && poll_now_ns() >= deadline) {
            if (waited || !have_real)
                break;
            // Even timeout zero must harvest once, then re-scan readiness.
            harvesting = true;
        }

        if (!have_real) {
            // Look again at least once per second, as below.
            uint64_t now = poll_now_ns();
            uint64_t ns = timeout ? (deadline > now ? deadline - now : 0) : 1000000000ULL;
            unlock(&poll_->lock);
            if (ns < SPIN_NS || !spin_for_notify(&me.told, seen)) {
                current->blocking = true;
                poll_sleep(&me, seen, ns < 1000000000ULL ? ns : 1000000000ULL);
                current->blocking = false;
            }
            lock(&poll_->lock);
            waited = true;
            continue;
        }

        // Only the kernel's own members can tell so quickly. Whether they did
        // or not, the members have to be looked at again: the lock was free.
        if (have_own && !spun && !harvesting && (!timeout || deadline - poll_now_ns() > SPIN_NS)) {
            unlock(&poll_->lock);
            spun = !spin_for_notify(&me.told, seen);
            lock(&poll_->lock);
            continue;
        }
        spun = false;

wait_backend:;
        // A look at the host's events that does not sleep needs no pipe.
        bool sleeps = !harvesting;
        if (sleeps) {
            res = poll_host_enter(poll_);
            if (res < 0)
                break;
        }
        // wait for a ready notification
        unsigned listen_count = current->sockrestart.count;
        list_for_each_entry(&poll_->poll_fds, poll_fd, fds) {
            sockrestart_begin_listen_wait(poll_fd->fd);
        }
        listen_count = current->sockrestart.count - listen_count;
        unlock(&poll_->lock);
        int err;
        int saved_errno;
        struct real_poll_event e[4];
        // Re-check signals at least once per second, but never restart the
        // caller's relative timeout after an event or sockrestart retry.
        struct timespec bounded_timeout;
        struct timespec *wait_timeout = &bounded_timeout;
        current->blocking = true;
        if (!harvesting && spurious >= 64) {
            uint64_t now = poll_now_ns();
            uint64_t ns = timeout ? (deadline > now ? deadline - now : 0) : 1000000;
            if (ns > 1000000) ns = 1000000;
            struct timespec pause = {.tv_nsec = ns};
            nanosleep(&pause, NULL); // unlocked; at most 1ms and deadline-bounded
        }
        bool restart;
        do {
            uint64_t now = poll_now_ns();
            uint64_t ns = harvesting ? 0 : timeout ? (deadline > now ? deadline - now : 0) : 1000000000ULL;
            if (ns > 1000000000ULL) ns = 1000000000ULL;
            bounded_timeout = (struct timespec) {.tv_sec = ns / 1000000000ULL, .tv_nsec = ns % 1000000000ULL};
            err = sleeps ? real_poll_sleep(poll_, e, sizeof(e)/sizeof(e[0]), wait_timeout) :
                real_poll_wait(&poll_->real, e, sizeof(e)/sizeof(e[0]), wait_timeout);
            saved_errno = errno;
            restart = err < 0 && saved_errno == EINTR && sockrestart_should_restart_listen_wait();
            if (restart && (harvesting || (timeout && poll_now_ns() >= deadline))) {
                // Internal restart at expiry is not a guest signal. Re-scan
                // readiness/signals once, then return the ordinary timeout.
                err = 0;
                break;
            }
        } while (restart && !(current->exiting || current->group == NULL));
        current->blocking = false;
        // Balance the snapshot, not the possibly modified member list. A
        // socket can be removed/final-closed while the backend is sleeping.
        sockrestart_end_listen_wait_count(listen_count);
        task_status = poll_task_status(NULL);
        lock(&poll_->lock);
        if (sleeps) {
            poll_->host_waiters--;
            // On every way out: a byte left behind would make this set look
            // ready to the host's poller of an epoll it is a member of, again
            // and again.
            if (poll_->notified) {
                poll_drain_locked(poll_);
                took = true;
            }
        }
        if (err > 0) {
            // Also when the task has to leave now: the others are told below.
            took = true;
            poll_take_edges(poll_, e, err);
#if HAVE_KQUEUE
            atomic_fetch_add(&poll_->arrivals, 1);
#endif
        }
        if (task_status) { res = task_status; break; }
        waited = true;
        if (harvesting && (--harvest_left == 0 || err < 4))
            harvesting = false;
        // Host wakeups alone do not count as guest progress.
        if (err > 0) { if (spurious < 64) spurious++; }
        else spurious = 0;
        if (err == 0) continue; // next scan honours the absolute deadline

        if (err < 0) {
            errno = saved_errno;
            res = errno_map();
            break;
        }
    }

    list_remove(&me.link);
    poll_->waiters--;
    // The byte, and an edge, are told to one thread only. When it leaves
    // before it knows that nothing is left for the others, they look, too.
    if (took)
        poll_notify_locked(poll_);
    unlock(&poll_->lock);

    lock(me.lock);
    current->waiting_cond = NULL;
    unlock(me.lock);
    cond_destroy(&me.told);
    return res;
}

void poll_destroy(struct poll *poll) {
    struct poll_fd *poll_fd;
    struct poll_fd *tmp;
    lock(&poll->lock);
    assert(poll->waiters == 0);
restart:
    list_for_each_entry_safe(&poll->poll_fds, poll_fd, tmp, fds) {
        // Cleanup locks fd then poll. Never block in the opposite order.
        if (trylock(&poll_fd->fd->poll_lock) != 0) {
            unlock(&poll->lock);
            sched_yield();
            lock(&poll->lock);
            goto restart;
        }
        list_remove(&poll_fd->polls);
        list_remove(&poll_fd->fds);
        unlock(&poll_fd->fd->poll_lock);
        free(poll_fd);
    }

    list_for_each_entry_safe(&poll->pollfd_freelist, poll_fd, tmp, fds) {
        list_remove(&poll_fd->fds);
        free(poll_fd);
    }

    if (poll->real.fd != -1)
        real_poll_close(&poll->real);
    if (!poll->for_call) {
        safe_close(poll->notify_pipe[0]);
        safe_close(poll->notify_pipe[1]);
    }
    unlock(&poll->lock);
    free(poll);
}

// Platform-specific real_poll implementations

#if HAVE_EPOLL

static int real_poll_init(struct real_poll *real) {
    real->fd = epoll_create1(0);
    if (real->fd < 0)
        return -1;
    return 0;
}

static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout) {
    int timeout_millis = -1;
    if (timeout != NULL)
        timeout_millis = timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
    return epoll_wait(real->fd, (struct epoll_event *) events, max, timeout_millis);
}

static int real_poll_update(struct real_poll *real, int fd, int types, void *data) {
    // The host's MOD refuses EPOLLEXCLUSIVE.
    types &= ~(EPOLLONESHOT | POLL_EXCLUSIVE);
    if (types == 0) {
        // Deleting a registration that was never made is not an error here.
        int err = epoll_ctl(real->fd, EPOLL_CTL_DEL, fd, NULL);
        if (err < 0 && errno == ENOENT)
            return 0;
        return err;
    }
    struct epoll_event epevent = {.events = types, .data.ptr = data};
    int err = epoll_ctl(real->fd, EPOLL_CTL_MOD, fd, &epevent);
    if (err < 0 && errno == ENOENT)
        err = epoll_ctl(real->fd, EPOLL_CTL_ADD, fd, &epevent);
    return err;
}

static void *rpe_data(struct real_poll_event *rpe) {
    return rpe->real.data.ptr;
}
static void rpe_set_data(struct real_poll_event *rpe, void *data) {
    rpe->real.data.ptr = data;
}
static int rpe_events(struct real_poll_event *rpe) {
    return rpe->real.events;
}

#elif HAVE_KQUEUE

static int real_poll_init(struct real_poll *real) {
    real->fd = kqueue();
    if (real->fd < 0)
        return -1;
    return 0;
}

static int real_poll_update(struct real_poll *real, int fd, int types, void *data) {
    struct kevent e[3] = {
        {.filter = EVFILT_READ, .flags = types & (POLL_READ | POLL_HUP) ? EV_ADD : EV_DELETE},
        {.filter = EVFILT_WRITE, .flags = types & POLL_WRITE ? EV_ADD : EV_DELETE},
        // On a socket this tells of all there is to read, not of errors and
        // urgent data alone, so once for each arrival: a waiter that asked for
        // something else would be woken again and again.
        {.filter = EVFILT_EXCEPT, .flags = types & (POLL_ERR | POLL_PRI) ? EV_ADD | EV_CLEAR : EV_DELETE,
            .fflags = types & POLL_PRI ? NOTE_OOB : 0},
    };
    if (!(types & POLL_READ) && types & POLL_HUP) {
        // Set the low water mark really high so we'll only get woken up on a hangup
        e[0].fflags = NOTE_LOWAT;
        e[0].data = INT_MAX;
        e[0].flags |= EV_CLEAR; // full pipes may ignore NOTE_LOWAT; contain rejected wakes
    }
    for (int i = 0; i < 3; i++) {
        e[i].ident = fd;
        e[i].udata = data;
        e[i].flags |= EV_RECEIPT;
        if (types & POLL_EDGETRIGGERED)
            e[i].flags |= EV_CLEAR;
    }

    return kevent(real->fd, e, 3, e, 3, NULL);
}

static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout) {
    return kevent(real->fd, NULL, 0, (struct kevent *) events, max, timeout);
}

static void *rpe_data(struct real_poll_event *rpe) {
    return rpe->real.udata;
}
static void rpe_set_data(struct real_poll_event *rpe, void *data) {
    rpe->real.udata = data;
}
static int rpe_events(struct real_poll_event *rpe) {
    if (rpe->real.filter == EVFILT_READ) {
        int events = 0;
        if (rpe->real.data > 0)
            events |= POLL_READ;
        if (rpe->real.flags & EV_EOF)
            events |= POLL_HUP;
        return events;
    }
    if (rpe->real.filter == EVFILT_WRITE) return POLL_WRITE;
    if (rpe->real.filter == EVFILT_EXCEPT) return POLL_ERR | (rpe->real.fflags & NOTE_OOB ? POLL_PRI : 0);
    return 0;
}

#endif

static void real_poll_close(struct real_poll *real) {
    safe_close(real->fd);
}

// --- Signals about descriptors ---
//
// A descriptor with O_ASYNC, F_NOTIFY or, on a TCP socket, an owner for
// SIGURG has a struct fd_async; any other costs one look at a pointer. A
// socket or a named FIFO is ready when the host says so: its host descriptor
// is in two host pollers of this section's own, edge triggered, so that every
// arrival is told once. A pipe, a terminal, inotify and /dev/fuse say so
// through poll_wakeup, and a directory through fd_async_note; those only put
// the descriptor on a list, as they are called with all kinds of locks held.
//
// One host thread, made when the first descriptor asks, waits for all of it
// and sends the signals. A process that has asked for signals also sends what
// is due at the end of each of its own system calls (receive_signals), so
// that a program that writes into its own pipe has the signal when write()
// returns, as on Linux.
//
// async_lock is held while events are taken and their signals sent, which
// makes that promise hold also when the thread was first. Lock order: a
// descriptor table's lock, async_lock, then pids_lock or a poll_lock; within
// a poll_lock, async_due_lock.

struct fd_async {
    struct fd *fd;
    bool directory;      // F_NOTIFY; O_ASYNC is fd->async_on
    fd_t number;         // si_fd of each: the descriptor it was asked with
    fd_t directory_number;
    int watched[2];      // what the host pollers watch for
    bool urgent_told;    // of the urgent byte that is waiting
#if HAVE_KQUEUE
    int64_t after_urgent; // how much had come after it then
#else
    unsigned urgent_reads; // the receives done then
#endif
    // async_due_lock
    int due;
    struct list due_link;
};

static lock_t async_lock = LOCK_INITIALIZER;
static lock_t async_due_lock = LOCK_INITIALIZER;
static struct list async_due = LIST_INITIALIZER(async_due);
static bool async_started;
// What there is to read, and room to write: apart, since a host tells of
// everything a descriptor is ready for when one of them is news.
static struct real_poll async_polls[2];
// Those two, and a pipe that is written when async_due gets an entry.
static struct real_poll async_outer;
static int async_pipe[2];

static void async_note_locked(struct fd *fd, int events) {
    struct fd_async *async = fd->async;
    // The host tells of the others.
    if (async == NULL || async->watched[0] || async->watched[1])
        return;
    lock(&async_due_lock);
    bool first = async->due == 0;
    async->due |= events;
    if (first)
        list_add_tail(&async_due, &async->due_link);
    unlock(&async_due_lock);
    if (first) {
        ssize_t written;
        do {
            written = write(async_pipe[1], "", 1);
        } while (written < 0 && errno == EINTR);
    }
}

void fd_async_note(struct fd *fd, int events) {
    lock(&fd->poll_lock);
    async_note_locked(fd, events);
    unlock(&fd->poll_lock);
}

static void async_send(struct fd_async *async, bool room, int events) {
    struct fd *fd = async->fd;
    if (events & ASYNC_DIRECTORY && async->directory)
        send_io_signal(&fd->owner, async->directory_number, IO_MSG_);
    if (events & POLL_PRI) {
        send_urgent_signal(&fd->owner);
        if (fd->async_on && fd->owner.signal != 0)
            send_io_signal(&fd->owner, async->number, IO_PRI_);
    }
    if (!fd->async_on)
        return;
    if (fd->ops == &pipe_fdops) {
        // Only what concerns this end is told (pipe_tell in fs/pipe.c).
        if (events & (POLL_READ | POLL_HUP))
            send_io_signal(&fd->owner, async->number, IO_IN_);
        if (events & (POLL_WRITE | POLL_ERR))
            send_io_signal(&fd->owner, async->number, IO_OUT_);
        return;
    }
    bool socket = fd->ops == &socket_fdops;
    if (room) {
        // A socket tells of room only to one that found none.
        if (events && (!socket || atomic_exchange(&fd->async_full, false)))
            send_io_signal(&fd->owner, async->number, IO_OUT_);
        return;
    }
    if (socket && events & (POLL_HUP | POLL_ERR)) {
        int waiting = 0;
        if (ioctl(fd->real_fd, FIONREAD, &waiting) == 0 && waiting > 0)
            send_io_signal(&fd->owner, async->number, IO_IN_);
        send_io_signal(&fd->owner, async->number, events & POLL_HUP ? IO_HUP_ : IO_ERR_);
    } else if (events & (POLL_READ | POLL_RDHUP | POLL_HUP | POLL_ERR)) {
        send_io_signal(&fd->owner, async->number, IO_IN_);
    }
}

static int async_event_types(struct real_poll_event *event);

// Takes what has happened and sends its signals, but for skip, whose host
// watch is new: that a descriptor is ready already is no news. Returns
// whether anything had. async_lock held.
static bool async_harvest(struct fd_async *skip) {
    bool any = false;
    for (int room = 0; room < 2; room++) {
        // A bound, for a host that has the same event again and again.
        for (int pass = 0; pass < 64; pass++) {
            struct real_poll_event events[16];
            struct timespec now = {0};
            int count = real_poll_wait(&async_polls[room], events, 16, &now);
            for (int i = 0; i < count; i++) {
                struct fd_async *async = rpe_data(&events[i]);
                any = true;
                if (async != skip)
                    async_send(async, room, async_event_types(&events[i]));
            }
            if (count < 16)
                break;
        }
    }
    for (;;) {
        lock(&async_due_lock);
        if (list_empty(&async_due)) {
            unlock(&async_due_lock);
            return any;
        }
        struct fd_async *async = list_first_entry(&async_due, struct fd_async, due_link);
        list_remove(&async->due_link);
        int events = async->due;
        async->due = 0;
        unlock(&async_due_lock);
        any = true;
        async_send(async, false, events);
    }
}

void fd_async_deliver(void) {
    lock(&async_lock);
    if (async_started)
        async_harvest(NULL);
    unlock(&async_lock);
}

static void *async_thread(void *UNUSED(arg)) {
    unsigned idle = 0;
    for (;;) {
        struct real_poll_event events[3];
        int count = real_poll_wait(&async_outer, events, 3, NULL);
        if (count < 0 && errno == EINTR)
            continue;
        char bytes[64];
        while (read(async_pipe[0], bytes, sizeof(bytes)) == sizeof(bytes))
            ;
        lock(&async_lock);
        bool any = async_harvest(NULL);
        unlock(&async_lock);
        // Often another thread was first; a host that goes on waking this
        // one for nothing must not keep it busy.
        idle = any ? 0 : idle + 1;
        if (idle > 64) {
            const struct timespec pause = {0, 1000 * 1000};
            nanosleep(&pause, NULL);
        }
    }
    return NULL;
}

// async_lock held.
static int async_start(void) {
    if (async_started)
        return 0;
    int err = _ENOMEM;
    struct real_poll *polls[3] = {&async_polls[0], &async_polls[1], &async_outer};
    int made = 0;
    async_pipe[0] = async_pipe[1] = -1;
    while (made < 3 && real_poll_init(polls[made]) == 0) {
        fcntl(polls[made]->fd, F_SETFD, FD_CLOEXEC);
        made++;
    }
    if (made < 3 || pipe(async_pipe) < 0)
        goto fail;
    for (int i = 0; i < 2; i++) {
        fcntl(async_pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(async_pipe[i], F_SETFD, FD_CLOEXEC);
        if (real_poll_update(&async_outer, async_polls[i].fd, POLL_READ, NULL) < 0)
            goto fail;
    }
    if (real_poll_update(&async_outer, async_pipe[0], POLL_READ, NULL) < 0)
        goto fail;
    // The thread takes no signal meant for another.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t thread;
    int failed = pthread_create(&thread, NULL, async_thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (failed)
        goto fail;
    pthread_detach(thread);
    async_started = true;
    return 0;
fail:
    for (int i = 0; i < made; i++)
        real_poll_close(polls[i]);
    if (async_pipe[0] >= 0) {
        safe_close(async_pipe[0]);
        safe_close(async_pipe[1]);
    }
    return err;
}

#if HAVE_EPOLL

static int async_watch(bool room, int fd, int types, void *data) {
    if (types)
        types |= (int) POLL_EDGETRIGGERED;
    return real_poll_update(&async_polls[room], fd, types, data) < 0 ? errno_map() : 0;
}

// The host has an event for everything that arrives, with EPOLLPRI as long as
// an urgent byte waits: the same one as before when nothing was read since.
static int async_event_types(struct real_poll_event *event) {
    struct fd_async *async = rpe_data(event);
    int types = rpe_events(event);
    if (!(types & POLL_PRI)) {
        async->urgent_told = false;
        return types;
    }
    unsigned begun = atomic_load(&async->fd->async_reads[0]);
    unsigned done = atomic_load(&async->fd->async_reads[1]);
    if (async->urgent_told && begun == done && done == async->urgent_reads)
        types &= ~POLL_PRI;
    async->urgent_told = true;
    async->urgent_reads = done;
    return types;
}

#elif HAVE_KQUEUE

static int async_watch(bool room, int fd, int types, void *data) {
    struct kevent e[2] = {
        {.filter = room ? EVFILT_WRITE : EVFILT_READ,
            .flags = types & (POLL_READ | POLL_WRITE) ? EV_ADD | EV_CLEAR : EV_DELETE},
        {.filter = EVFILT_EXCEPT, .fflags = NOTE_OOB,
            .flags = types & POLL_PRI ? EV_ADD | EV_CLEAR : EV_DELETE},
    };
    int count = room ? 1 : 2;
    bool added[2];
    for (int i = 0; i < count; i++) {
        e[i].ident = fd;
        e[i].udata = data;
        added[i] = e[i].flags & EV_ADD;
        e[i].flags |= EV_RECEIPT;
    }
    if (kevent(async_polls[room].fd, e, count, e, count, NULL) < 0)
        return errno_map();
    for (int i = 0; i < count; i++) {
        if (added[i] && e[i].flags & EV_ERROR && e[i].data != 0) {
            errno = (int) e[i].data;
            return errno_map();
        }
    }
    return 0;
}

// Whether an event of EVFILT_EXCEPT is a new urgent byte. The host has it for
// everything that arrives, with NOTE_OOB as long as the program has not read
// as far as the last urgent byte.
static bool async_urgent_news(struct fd_async *async, struct kevent *event) {
    if (!(event->fflags & NOTE_OOB)) {
        async->urgent_told = false;
        return false;
    }
    int in_line = 0;
    socklen_t len = sizeof(in_line);
    char byte;
    getsockopt(async->fd->real_fd, SOL_SOCKET, SO_OOBINLINE, &in_line, &len);
    if (!in_line && recv(async->fd->real_fd, &byte, 1, MSG_OOB | MSG_PEEK | MSG_DONTWAIT) != 1) {
        async->urgent_told = false; // taken already
        return false;
    }
    // More behind the same one.
    bool news = !async->urgent_told || event->data <= async->after_urgent;
    async->urgent_told = true;
    async->after_urgent = event->data;
    return news;
}

static int async_event_types(struct real_poll_event *event) {
    struct fd *fd = ((struct fd_async *) event->real.udata)->fd;
    if (event->real.filter == EVFILT_EXCEPT)
        return async_urgent_news(event->real.udata, &event->real) ? POLL_PRI : 0;
    if (event->real.filter == EVFILT_WRITE)
        return POLL_WRITE;
    int types = POLL_READ;
    if (event->real.flags & EV_EOF) {
        // The peer of a Unix socket is gone; that of a TCP one may only have
        // finished sending.
        types |= fd->ops == &socket_fdops && fd->socket.domain == AF_LOCAL_ ? POLL_HUP : POLL_RDHUP;
        if (fd->ops == &socket_fdops && event->real.fflags != 0)
            types |= POLL_ERR;
    }
    return types;
}

#endif

static bool async_host_watched(struct fd *fd) {
    return fd->ops == &socket_fdops || fd->ops == &realfs_fdops;
}

// Watches for what async stands for now, or frees it when that is nothing.
// async_lock held.
static int async_update(struct fd_async *async) {
    struct fd *fd = async->fd;
    int want[2] = {0, 0};
    if (fd->async_on && async_host_watched(fd)) {
        int mode = fcntl(fd->real_fd, F_GETFL) & O_ACCMODE;
        if (mode != O_WRONLY)
            want[0] = POLL_READ | POLL_RDHUP;
        if (mode != O_RDONLY)
            want[1] = POLL_WRITE;
    }
    // Urgent data needs no O_ASYNC, only an owner.
    if (fd->owner.id != 0 && fd->ops == &socket_fdops && fd->socket.type == SOCK_STREAM_ &&
            (fd->socket.domain == AF_INET_ || fd->socket.domain == AF_INET6_))
        want[0] |= POLL_PRI;

    // What the descriptor is still to tell of is not lost to the new watch.
    if (async->watched[0] || async->watched[1])
        async_harvest(NULL);
    int err = 0;
    bool changed = false;
    for (int room = 0; room < 2; room++) {
        if (want[room] == async->watched[room])
            continue;
        int e = async_watch(room, fd->real_fd, want[room], async);
        if (e < 0 && want[room] != 0) {
            err = e;
            async_watch(room, fd->real_fd, 0, async);
            want[room] = 0;
        }
        async->watched[room] = want[room];
        changed = true;
    }
    if (changed)
        async_harvest(async);
    if (fd->async_on || async->directory || want[0] || want[1])
        return err;

    lock(&fd->poll_lock);
    fd->async = NULL;
    lock(&async_due_lock);
    if (async->due != 0)
        list_remove(&async->due_link);
    unlock(&async_due_lock);
    unlock(&fd->poll_lock);
    free(async);
    return err;
}

// The fd_async of fd, made if there is none. async_lock held.
static int async_get(struct fd *fd, struct fd_async **out) {
    int err = async_start();
    if (err < 0)
        return err;
    struct fd_async *async = fd->async;
    if (async == NULL) {
        async = calloc(1, sizeof(*async));
        if (async == NULL)
            return _ENOMEM;
        async->fd = fd;
        lock(&fd->poll_lock);
        fd->async = async;
        unlock(&fd->poll_lock);
    }
    *out = async;
    return 0;
}

int fd_async_set(struct fd *fd, fd_t f, bool on) {
    if (!on && fd->async == NULL)
        return 0;
    // A terminal's signals go to its foreground process group, or to the
    // one who asks, unless another owner was named.
    if (on && fd->ops == &tty_dev.fd) {
        int group = fd->tty->fg_group;
        fd_owner_set(fd, group != 0 ? -group : current->tgid, false, false);
    }
    struct fd_async *async = NULL;
    lock(&async_lock);
    int err = 0;
    if (on)
        err = async_get(fd, &async);
    else
        async = fd->async;
    if (err == 0 && async != NULL && fd->async_on != on) {
        fd->async_on = on;
        async->number = f;
        err = async_update(async);
        if (err < 0 && on) {
            fd->async_on = false;
            async_update(async);
        }
    }
    unlock(&async_lock);
    if (err == 0 && on)
        atomic_store(&current->group->uses_async, true);
    return err;
}

int fd_async_set_directory(struct fd *fd, fd_t f, bool on) {
    if (!on && fd->async == NULL)
        return 0;
    struct fd_async *async = NULL;
    lock(&async_lock);
    int err = 0;
    if (on)
        err = async_get(fd, &async);
    else
        async = fd->async;
    if (async != NULL) {
        async->directory = on;
        async->directory_number = f;
        async_update(async);
    }
    unlock(&async_lock);
    if (err == 0 && on)
        atomic_store(&current->group->uses_async, true);
    return err;
}

int fd_owner_set(struct fd *fd, int who, bool is_thread, bool force) {
    struct fd_owner owner = {.id = who, .is_thread = is_thread, .uid = current->uid, .euid = current->euid};
    if (who != 0) {
        lock(&pids_lock);
        struct pid *pid = pid_get(who < 0 ? -who : who);
        if (pid != NULL)
            owner.serial = pid->serial;
        unlock(&pids_lock);
        if (pid == NULL)
            return _ESRCH;
    }
    lock(&async_lock);
    if (force || fd->owner.id == 0) {
        owner.signal = fd->owner.signal;
        fd->owner = owner;
        // SIGURG for a TCP socket; it is not worth failing the call for.
        struct fd_async *async = fd->async;
        if (async != NULL || (who != 0 && fd->ops == &socket_fdops && fd->socket.type == SOCK_STREAM_ &&
                    fd->socket.domain != AF_LOCAL_ && async_get(fd, &async) == 0))
            async_update(async);
    }
    bool on = fd->async_on;
    unlock(&async_lock);
    // A child that takes over the descriptor its parent turned this on for:
    // its own signals come before its calls return, too.
    if (on && who != 0)
        atomic_store(&current->group->uses_async, true);
    return 0;
}

struct fd_owner fd_owner_get(struct fd *fd) {
    lock(&async_lock);
    struct fd_owner owner = fd->owner;
    unlock(&async_lock);
    if (owner.id == 0)
        return owner;
    // One that is gone is none.
    lock(&pids_lock);
    struct pid *pid = pid_get(owner.id < 0 ? -owner.id : owner.id);
    if (pid == NULL || pid->serial != owner.serial)
        owner.id = 0;
    unlock(&pids_lock);
    return owner;
}

void fd_owner_set_signal(struct fd *fd, int sig) {
    lock(&async_lock);
    fd->owner.signal = sig;
    unlock(&async_lock);
}

// The host descriptor was replaced: the host forgot the old one's watches.
static void fd_async_reattach(struct fd *fd) {
    if (fd->async == NULL)
        return;
    lock(&async_lock);
    struct fd_async *async = fd->async;
    if (async != NULL) {
        async->watched[0] = async->watched[1] = 0;
        async_update(async);
    }
    unlock(&async_lock);
}

void fd_async_forget(struct fd *fd) {
    if (fd->async == NULL)
        return;
    lock(&async_lock);
    struct fd_async *async = fd->async;
    if (async != NULL) {
        fd->async_on = async->directory = false;
        fd->owner.id = 0;
        async_update(async);
    }
    unlock(&async_lock);
}

