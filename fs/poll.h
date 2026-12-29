#ifndef FS_POLL_H
#define FS_POLL_H
#include "kernel/fs.h"

struct real_poll {
    int fd;
};

struct poll {
    struct list poll_fds;
    // The host's poller: -1 in the set of a poll or select none of whose
    // members has a host descriptor.
    struct real_poll real;
    // Threads in poll_wait, and what they are told with (fs/poll.c). A thread
    // sleeps on a condition of its own, for which nothing has to be made,
    // unless a member has a host descriptor: then it sleeps in the host's
    // poller, and what this kernel has to say goes through notify_pipe.
    int waiters;
    struct list waiting;
    int host_waiters; // those of them asleep in the host's poller
    bool notified;    // there is a byte in notify_pipe
    // -1 until a thread first sleeps in the host's poller. An epoll then keeps
    // it: a program with one waits again and again, and making and closing the
    // pipe took longer than the rest of a wait. That costs the host two
    // descriptors for each epoll in use with sockets or host files. The set
    // of a poll or select is gone after the call and borrows the pipe its
    // thread keeps for futexes.
    int notify_pipe[2];
    bool for_call; // the set of a poll or select, only this thread's
#ifdef __APPLE__
    // Set for good once the epoll is a member of another with EPOLLET
    // (poll_tell_arrivals in fs/poll.c), and how often its members have had
    // news since.
    bool tells_arrivals;
    atomic_uint arrivals;
#endif

    // This is used to solve the race/UaF described here: https://lwn.net/Articles/520012/
    // thread 1: calls poll_wait, real_poll_wait returns an event with a pointer to a poll_fd
    // thread 2: calls poll_del_fd which frees the same poll_fd
    //
    // This can't be solved by adding locks because thread 1 could get
    // suspended after real_poll_wait returns but before it has a chance to
    // lock anything.
    //
    // An attempt was made to solve this with a Linux kernel patch, which
    // almost went in 3.7 but was backed out after discussion at
    // https://lkml.org/lkml/2012/10/16/302, and anyway wouldn't have solved
    // the problem on Darwin. My solution is to just not free poll_fds, and
    // instead move them to a freelist. Reuse only when no waiters remain,
    // otherwise a stale backend event can name an unrelated new registration.
    struct list pollfd_freelist;

    lock_t lock;

    // The epoll descriptor this is the set of, or NULL for a poll or select.
    // Never retained: closing it takes the set apart first.
    struct fd *owner;
};

struct poll_fd {
    // locked by containing struct poll
    struct fd *fd;
    // Guest fd number this registration was made with. Linux keys epoll
    // registrations on the (fd number, open file description) PAIR: two
    // different fd numbers referring to the same description (dup) may both
    // be registered in one epoll set. Matching on struct fd alone returned
    // a false EEXIST for that case (observed with bun, which dups stdout
    // and stderr — sharing one description after the shell's dup2(1,2) —
    // and registers both dups in its event loop).
    int fd_no;
    struct list fds;
    int types;
    // What the program asked for: types has POLL_READ where that was
    // POLL_RDNORM alone, and so on.
    int asked;
    union poll_fd_info {
        void *ptr;
        int fd;
        uint64_t num;
    } info;
    // Used to implement edge-triggered notifications. When an event is
    // returned its bits are set here, and those bits are ignored on the next
    // call to poll_wait. The bits are cleared by poll_wakeup.
    int triggered_types;
    // A fired POLL_ONESHOT registration is DISABLED in place (Linux keeps
    // the registration and re-arms it on EPOLL_CTL_MOD), never unlinked from
    // inside poll_wait: unlinking there holds only poll->lock while
    // poll_wakeup walks fd->poll_fds under fd->poll_lock, so the tty input
    // thread would race the free and crash. Written under poll->lock.
    bool oneshot_fired;
#ifdef __APPLE__
    unsigned arrivals; // of an epoll that is the member, when last looked at
#endif
    // A file without a poll operation (Linux DEFAULT_POLLMASK): a host fd
    // the host poller cannot watch (see host_fd_unpollable_by_type in
    // fs/poll.c), or an emulated fd whose ops have no poll (procfs, tmpfs).
    // Only poll/select registrations get here; they report the fd ready for
    // reading and writing. Set once at registration.
    bool always_ready;

    // locked by containing struct fd
    struct poll *poll;
    struct list polls;
};

// these are defined in system headers somewhere
#undef POLL_IN
#undef POLL_OUT
#undef POLL_MSG
#undef POLL_ERR
#undef POLL_PRI
#undef POLL_HUP

#define POLL_READ 1
#define POLL_PRI 2
#define POLL_WRITE 4
#define POLL_ERR 8
#define POLL_HUP 16
#define POLL_NVAL 32
#define POLL_RDNORM 0x40  // comes with POLL_READ
#define POLL_WRNORM 0x100 // comes with POLL_WRITE
#define POLL_WRBAND 0x200 // too, for a socket other than TCP's
#define POLL_RDHUP 0x2000 // the peer sends no more
// epoll's EPOLLEXCLUSIVE: kept on the registration, so that a later
// EPOLL_CTL_MOD fails as on Linux, and never given to the host. Every waiter
// is woken; Linux promises one or more.
#define POLL_EXCLUSIVE (1 << 28)
#define POLL_ONESHOT (1 << 30)
#define POLL_EDGETRIGGERED (1ul << 31)
struct poll_event {
    struct fd *fd;
    int types;
};
struct poll *poll_create(void);
// The set of one poll or select: only the thread that made it waits on it. It
// has no host descriptor of its own before a member needs one.
struct poll *poll_create_for_call(void);
// Registrations are keyed on the (guest fd number, struct fd) pair to match
// Linux epoll semantics; fd_no is the guest fd number the caller used.
bool poll_has_fd(struct poll *poll, struct fd *fd, int fd_no);
int poll_add_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info);
// poll_add_fd with flags. POLL_ADD_ALLOW_UNPOLLABLE is for poll/select: a host
// fd the host poller refuses (regular file, directory, /dev/null, ...) is
// accepted and always reported ready. Without it (epoll) such an fd fails
// with EPERM, as epoll_ctl does on Linux.
#define POLL_ADD_ALLOW_UNPOLLABLE 1
int poll_add_fd_flags(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info, int flags);
int poll_mod_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info);
int poll_del_fd(struct poll *poll, struct fd *fd, int fd_no);
// The poll operation of an epoll descriptor: readable when a member is ready.
int poll_nested_poll(struct fd *fd);
// poll_add_fd of one epoll descriptor to another's set: ELOOP when that would
// close a circle or make a chain of more than five.
int poll_add_nested(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info);
// Indicates that the specified events have been triggered. Each call will
// generate a new edge-triggered notification.
// please do not call this while holding any locks you would acquire in your poll operation
void poll_wakeup(struct fd *fd, int events);
// Wakes the waiters of poll for another look at its members. poll->lock held.
void poll_notify_locked(struct poll *poll);
// Between two looks at what another thread is about to change.
static inline void spin_pause(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb");
#elif defined(__x86_64__)
    __asm__ volatile("pause");
#endif
}
// Before a sleep on cond: looks for a few microseconds, if that has paid
// lately, whether a notify comes after the seen ones (cond->notified, taken
// before the caller last looked at what it waits for). Call it with no lock.
bool spin_for_notify(cond_t *cond, unsigned long seen);
// Waits for events on the fds in this poll, and calls the callback for each one found.
// Returns the number of times the callback returned 1, or negative for error.
typedef int (*poll_callback_t)(void *context, int types, union poll_fd_info info);
int poll_wait(struct poll *poll, poll_callback_t callback, void *context, struct timespec *timeout);
// Caller must own the last set reference (no active operations/waiters).
// Concurrent final-close of member fds is supported via trylock/restart.
void poll_destroy(struct poll *poll);

// for fd_close
void poll_cleanup_fd(struct fd *fd);

// --- Signals about descriptors (O_ASYNC, F_NOTIFY, urgent data) ---
// Whether O_ASYNC can be turned on for fd (kernel/fs.c).
bool fd_takes_async(struct fd *fd);
// Turns O_ASYNC on, with f as the number its signals give, or off.
int fd_async_set(struct fd *fd, fd_t f, bool on);
// The same for the signals of F_NOTIFY.
int fd_async_set_directory(struct fd *fd, fd_t f, bool on);
// The owner of fd, for F_SETOWN and its kin: who is a process ID, or minus a
// process group ID, or 0. Without force an owner already there stays.
int fd_owner_set(struct fd *fd, int who, bool is_thread, bool force);
struct fd_owner fd_owner_get(struct fd *fd);
void fd_owner_set_signal(struct fd *fd, int sig);
// Something happened to fd: POLL_* bits, or ASYNC_DIRECTORY. May be called
// with any lock held; the signal is sent later, without.
#define ASYNC_DIRECTORY (1 << 20)
void fd_async_note(struct fd *fd, int events);
// Sends the signals that are due. No locks held.
void fd_async_deliver(void);
// for fd_close
void fd_async_forget(struct fd *fd);
// The host descriptor behind fd was replaced by dup2 onto the same number:
// the host dropped the registrations of the old open file, so make them again
// on the new one, in every poll that holds fd.
void poll_real_reattach(struct fd *fd);

#endif
