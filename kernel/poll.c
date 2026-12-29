#include <string.h>
#include "debug.h"
#include "kernel/personality.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "kernel/calls.h"

static int user_read_or_zero(addr_t addr, void *data, size_t size) {
    if (addr == 0)
        memset(data, 0, size);
    else if (user_read(addr, data, size))
        return _EFAULT;
    return 0;
}

#define SELECT_READ (POLL_READ | POLL_HUP | POLL_ERR)
#define SELECT_WRITE (POLL_WRITE | POLL_ERR)
#define SELECT_EX (POLL_PRI)
struct select_context {
    char *readfds;
    char *writefds;
    char *exceptfds;
    // the sets the caller asked about; results only ever go into these
    char *want_read;
    char *want_write;
    char *want_except;
};
static int select_event_callback(void *context, int types, union poll_fd_info info) {
    struct select_context *c = context;
    bool hit = false;
    if (types & SELECT_READ && bit_test(info.fd, c->want_read)) {
        bit_set(info.fd, c->readfds);
        hit = true;
    }
    if (types & SELECT_WRITE && bit_test(info.fd, c->want_write)) {
        bit_set(info.fd, c->writefds);
        hit = true;
    }
    if (types & SELECT_EX && bit_test(info.fd, c->want_except)) {
        bit_set(info.fd, c->exceptfds);
        hit = true;
    }
    return hit ? 1 : 0;
}

// Linux's default fs.nr_open: no Linux process has a descriptor at or above
// it, whatever RLIMIT_NOFILE says (root may raise that without bound here).
#define SELECT_MAX_FDS (1 << 20)
// Sets for up to this many descriptors (FD_SETSIZE) live on the stack.
#define SELECT_STACK_FDS 1024

static dword_t select_sets(fd_t nfds, char *sets, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, struct timespec *timeout_addr, const char *name);

static dword_t select_common(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, struct timespec *timeout_addr, const char *name) {
    if (nfds < 0 || (unsigned) nfds > rlimit(RLIMIT_NOFILE_) || nfds > SELECT_MAX_FDS)
        return _EINVAL;
    // Six sets: the three the caller passed and copies of what it asked.
    char stack_sets[6 * BITS_SIZE(SELECT_STACK_FDS)];
    if (nfds <= SELECT_STACK_FDS)
        return select_sets(nfds, stack_sets, readfds_addr, writefds_addr, exceptfds_addr, timeout_addr, name);
    char *sets = malloc(6 * BITS_SIZE(nfds));
    if (sets == NULL)
        return _ENOMEM;
    dword_t err = select_sets(nfds, sets, readfds_addr, writefds_addr, exceptfds_addr, timeout_addr, name);
    free(sets);
    return err;
}

static dword_t select_sets(fd_t nfds, char *sets, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, struct timespec *timeout_addr, const char *name) {
    size_t fdset_size = BITS_SIZE(nfds);
    char *readfds = sets, *writefds = sets + fdset_size, *exceptfds = sets + 2 * fdset_size;
    char *want_read = sets + 3 * fdset_size, *want_write = sets + 4 * fdset_size, *want_except = sets + 5 * fdset_size;
    if (user_read_or_zero(readfds_addr, readfds, fdset_size))
        return _EFAULT;
    if (user_read_or_zero(writefds_addr, writefds, fdset_size))
        return _EFAULT;
    if (user_read_or_zero(exceptfds_addr, exceptfds, fdset_size))
        return _EFAULT;

    STRACE("%s(%d, 0x%x, 0x%x, 0x%x, 0x%x {%lus %luns}) ",
           name, nfds, readfds_addr, writefds_addr, exceptfds_addr,
           timeout_addr, timeout_addr ? timeout_addr->tv_sec : 0,
           timeout_addr ? timeout_addr->tv_nsec : 0);

    struct poll *poll = poll_create_for_call();
    if (IS_ERR(poll))
        return PTR_ERR(poll);

    struct fd **held = calloc(nfds ? (size_t) nfds : 1, sizeof(*held));
    if (!held) { poll_destroy(poll); return _ENOMEM; }
    int err = 0;
    for (fd_t i = 0; i < nfds; i++) {
        int events = 0;
        if (bit_test(i, readfds))
            events |= SELECT_READ;
        if (bit_test(i, writefds))
            events |= SELECT_WRITE;
        if (bit_test(i, exceptfds))
            events |= SELECT_EX;
        if (events != 0) {
            STRACE("%d{%s%s%s} ", i,
                    bit_test(i, readfds) ? "r" : "",
                    bit_test(i, writefds) ? "w" : "",
                    bit_test(i, exceptfds) ? "x" : "");
            struct fd *fd = held[i] = f_get_retained(i);
            if (fd == NULL) { err = _EBADF; goto out; }
            err = poll_add_fd_flags(poll, fd, i, events, (union poll_fd_info) i, POLL_ADD_ALLOW_UNPOLLABLE);
            if (err < 0) goto out;
        }
    }
    STRACE("...\n");

    memcpy(want_read, readfds, fdset_size);
    memcpy(want_write, writefds, fdset_size);
    memcpy(want_except, exceptfds, fdset_size);
    memset(readfds, 0, fdset_size);
    memset(writefds, 0, fdset_size);
    memset(exceptfds, 0, fdset_size);
    struct select_context context = {readfds, writefds, exceptfds, want_read, want_write, want_except};
    err = poll_wait(poll, select_event_callback, &context, timeout_addr);
    if (err > 0) {
        // select returns the number of bits set in all three sets, so a
        // descriptor ready for both reading and writing counts twice.
        err = 0;
        for (fd_t i = 0; i < nfds; i++)
            err += bit_test(i, readfds) + bit_test(i, writefds) + bit_test(i, exceptfds);
    }
    STRACE("%d end %s ", current->pid, name);
    for (fd_t i = 0; i < nfds; i++) {
        if (bit_test(i, readfds) || bit_test(i, writefds) || bit_test(i, exceptfds)) {
            STRACE("%d{%s%s%s} ", i,
                    bit_test(i, readfds) ? "r" : "",
                    bit_test(i, writefds) ? "w" : "",
                    bit_test(i, exceptfds) ? "x" : "");
        }
    }
out:
    poll_destroy(poll);
    for (fd_t i = 0; i < nfds; i++)
        if (held[i]) fd_close(held[i]);
    free(held);
    if (err < 0)
        return err;

    if (readfds_addr && user_write(readfds_addr, readfds, fdset_size))
        return _EFAULT;
    if (writefds_addr && user_write(writefds_addr, writefds, fdset_size))
        return _EFAULT;
    if (exceptfds_addr && user_write(exceptfds_addr, exceptfds, fdset_size))
        return _EFAULT;
    return err;
}

dword_t sys_select(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, addr_t timeout_addr) {
    struct timespec timeout_ts = {};
    struct timespec *timeout_ts_addr = NULL;
    if (timeout_addr != 0) {
        struct timeval_ timeout_timeval;
        if (user_get(timeout_addr, timeout_timeval))
            return _EFAULT;
        timeout_ts = convert_timeval(timeout_timeval);
        timeout_ts_addr = &timeout_ts;
    }
    // XXX we do not implement the Linux behavior of writing the timeout with remaining time here.
    return select_common(nfds, readfds_addr, writefds_addr, exceptfds_addr, timeout_ts_addr, "select");
}

struct poll_context {
    struct pollfd_ *polls;
    struct fd **files;
    int nfds;
};
#define POLL_ALWAYS_LISTENING (POLL_ERR|POLL_HUP|POLL_NVAL)
static int poll_event_callback(void *context, int types, union poll_fd_info info) {
    struct poll_context *c = context;
    struct pollfd_ *polls = c->polls;
    int nfds = c->nfds;
    int res = 0;
    for (int i = 0; i < nfds; i++) {
        if (c->files[i] == info.ptr) {
            polls[i].revents = types & (polls[i].events | POLL_ALWAYS_LISTENING);
            res = 1;
        }
    }
    return res;
}
// Up to this many entries, the poll arrays live on the stack.
#define POLL_STACK_FDS 256

// timeout: NULL to wait without end.
static dword_t poll_entries(addr_t fds, dword_t nfds, struct timespec *timeout, struct pollfd_ *polls, struct fd **files);

static dword_t poll_common(addr_t fds, dword_t nfds, struct timespec *timeout) {
    // As for select: RLIMIT_NOFILE may be raised without bound here, and
    // Linux never lets it pass fs.nr_open.
    if (nfds > rlimit(RLIMIT_NOFILE_) || nfds > SELECT_MAX_FDS)
        return _EINVAL;
    if (nfds <= POLL_STACK_FDS) {
        struct pollfd_ polls[POLL_STACK_FDS];
        struct fd *files[POLL_STACK_FDS];
        return poll_entries(fds, nfds, timeout, polls, files);
    }
    struct pollfd_ *polls = malloc(nfds * sizeof(*polls));
    struct fd **files = malloc(nfds * sizeof(*files));
    dword_t res = polls && files ? poll_entries(fds, nfds, timeout, polls, files) : (dword_t) _ENOMEM;
    free(polls);
    free(files);
    return res;
}

dword_t sys_poll(addr_t fds, dword_t nfds, int_t timeout) {
    STRACE("poll(0x%x, %d, %d)", fds, nfds, timeout);
    struct timespec timeout_ts = {timeout / 1000, (timeout % 1000) * 1000000};
    return poll_common(fds, nfds, timeout < 0 ? NULL : &timeout_ts);
}

static dword_t poll_entries(addr_t fds, dword_t nfds, struct timespec *timeout, struct pollfd_ *polls, struct fd **files) {
    if (fds != 0 || nfds != 0)
        if (user_read(fds, polls, sizeof(struct pollfd_) * nfds))
            return _EFAULT;
    struct poll *poll = poll_create_for_call();
    if (IS_ERR(poll))
        return PTR_ERR(poll);

    for (unsigned i = 0; i < nfds; i++)
        STRACE(" {%d, %#x}", polls[i].fd, polls[i].events);
    STRACE("...\n");

    for (unsigned i = 0; i < nfds; i++) {
        files[i] = f_get_retained(polls[i].fd);
        // clear revents, which is reused to mark whether a pollfd has been added or not
        polls[i].revents = 0;
    }

    int res = 0;
    bool invalid = false;
    // convert polls array into poll_add_fd calls
    // FIXME this is quadratic
    for (unsigned i = 0; i < nfds; i++) {
        if (polls[i].fd < 0 || polls[i].revents)
            continue;

        // if the same fd is listed more than once, merge the events bits together
        int events = polls[i].events;
        polls[i].revents = 1;
        if (files[i] == NULL)
            continue;
        for (unsigned j = 0; j < nfds; j++) {
            if (polls[j].revents)
                continue;
            if (files[i] == files[j]) {
                events |= polls[j].events;
                polls[j].revents = 1;
            }
        }

        res = poll_add_fd_flags(poll, files[i], polls[i].fd, events | POLL_ALWAYS_LISTENING,
                (union poll_fd_info) (void *) files[i], POLL_ADD_ALLOW_UNPOLLABLE);
        if (res < 0) goto out_poll;
    }

    for (unsigned i = 0; i < nfds; i++) {
        polls[i].revents = 0;
        if (polls[i].fd >= 0 && files[i] == NULL) {
            polls[i].revents = POLL_NVAL;
            invalid = true;
        }
    }
    struct poll_context context = {polls, files, nfds};
    struct timespec no_wait = {0, 0};
    if (invalid)
        timeout = &no_wait;
    res = poll_wait(poll, poll_event_callback, &context, timeout);
    if (res >= 0) {
        // poll counts ready array entries, including duplicate fds and POLLNVAL.
        res = 0;
        for (unsigned i = 0; i < nfds; i++)
            if (polls[i].revents) res++;
    }
out_poll:
    poll_destroy(poll);
    for (unsigned i = 0; i < nfds; i++) {
        if (files[i] != NULL)
            fd_close(files[i]);
    }
    STRACE("%d end poll", current->pid);
    for (unsigned i = 0; i < nfds; i++)
        STRACE(" {%d, %#x}", polls[i].fd, polls[i].revents);

    if (res < 0)
        return res;
    if (fds != 0 || nfds != 0)
        if (user_write(fds, polls, sizeof(struct pollfd_) * nfds))
            return _EFAULT;
    return res;
}

// As Linux's poll_select_finish: the time left of a timeout that was not
// zero goes back to the caller's timespec, whatever the result, so that a
// wait restarted after a signal goes on with what is left.
static void poll_timeout_left(addr_t timeout_addr, const struct timespec *timeout, struct timespec start) {
    if (current->group->personality & STICKY_TIMEOUTS_)
        return;
    if (timeout_addr == 0 || timeout == NULL || timespec_is_zero(*timeout) || timespec_is_forever(*timeout))
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct timespec left = timespec_subtract(timespec_add(start, *timeout), now);
    if (!timespec_positive(left))
        left = (struct timespec) {0, 0};
    struct timespec_ left_ = {.sec = left.tv_sec, .nsec = left.tv_nsec};
    (void) user_put(timeout_addr, left_);
}

dword_t sys_pselect(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, addr_t timeout_addr, addr_t sigmask_addr) {
    struct timespec_ timeout_timespec;
    struct timespec timeout_ts;
    struct timespec *timeout_ts_addr = NULL;
    if (timeout_addr != 0) {
        if (user_get(timeout_addr, timeout_timespec))
            return _EFAULT;
        timeout_ts = convert_timespec(timeout_timespec);
        timeout_ts_addr = &timeout_ts;
    }
    // a system call can only take 6 parameters, so the last two need to be passed as a pointer to a struct
    struct {
        addr_t mask_addr;
        dword_t mask_size;
    } sigmask = {0};
#ifdef GUEST_ARM64
    struct {
        uint64_t mask_addr;
        uint64_t mask_size;
    } sigmask64 = {0};
    if (sigmask_addr && user_get(sigmask_addr, sigmask64))
        return _EFAULT;
    sigmask.mask_addr = (addr_t) sigmask64.mask_addr;
    sigmask.mask_size = (dword_t) sigmask64.mask_size;
#else
    if (sigmask_addr && user_get(sigmask_addr, sigmask))
        return _EFAULT;
#endif
    sigset_t_ mask;

    if (sigmask.mask_addr != 0) {
        int err = user_get_sigset(sigmask.mask_addr, sigmask.mask_size, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    dword_t res = select_common(nfds, readfds_addr, writefds_addr, exceptfds_addr, timeout_ts_addr, "pselect");
    poll_timeout_left(timeout_addr, timeout_ts_addr, start);
    return res;
}

dword_t sys_ppoll(addr_t fds, dword_t nfds, addr_t timeout_addr, addr_t sigmask_addr, dword_t sigsetsize) {
    // The whole timespec: whole milliseconds made a wait under one return at
    // once, and callers that wait in a loop spun (and a large tv_sec
    // overflowed).
    struct timespec timeout_ts;
    struct timespec *timeout = NULL;
    if (timeout_addr != 0) {
        struct timespec_ timeout_timespec;
        if (user_get(timeout_addr, timeout_timespec))
            return _EFAULT;
        if (timeout_timespec.sec < 0 || timeout_timespec.nsec < 0 || timeout_timespec.nsec >= 1000000000)
            return _EINVAL;
        timeout_ts = convert_timespec(timeout_timespec);
        timeout = &timeout_ts;
    }

    sigset_t_ mask;
    if (sigmask_addr != 0) {
        int err = user_get_sigset(sigmask_addr, sigsetsize, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }

    STRACE("ppoll(0x%x, %d, %lld.%09lds)", fds, nfds, timeout ? (long long) timeout->tv_sec : -1LL,
            timeout ? (long) timeout->tv_nsec : 0L);
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    dword_t res = poll_common(fds, nfds, timeout);
    poll_timeout_left(timeout_addr, timeout, start);
    return res;
}
