#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "fs/poll.h"
#include "fs/real.h"
#include "fs/tty.h"
#include "debug.h"

// As in Linux, a pipe is a row of slots of one page each. A write starts a
// new slot unless what it brings beyond whole pages fits behind the last one,
// so a write of up to PIPE_BUF (one page) goes in whole or waits.
#define PIPE_PAGE_ 4096u
#define PIPE_SLOTS_DEFAULT 16u
// Linux's PIPE_MIN_DEF_BUFFERS: what a pipe gets past pipe-user-pages-soft.
#define PIPE_SLOTS_FEW 2u
// The slots of all pipes together, whoever asks: a full pipe is memory of
// the app's.
#define PIPE_SLOTS_ALL 32768
#define CAP_SYS_RESOURCE_ 24

_Atomic int pipe_size_max = PIPE_SIZE_MAX_;
_Atomic int pipe_pages_soft = 16384;
static int slots_total;
static int pipes_total; // each may keep one page more than its slots
static lock_t slots_lock = LOCK_INITIALIZER; // for both; a leaf
static _Atomic unsigned pipe_inode_last = 1u << 20;

// Shared by the pipes a tee put the same bytes in.
struct pipe_page {
    union {
        atomic_uint refs;
        struct pipe_page *next; // in a list of spare pages
    };
    char data[PIPE_PAGE_];
};

struct pipe_slot {
    struct pipe_page *page;
    unsigned offset, len;
    bool packet; // written with O_DIRECT: read alone, the rest dropped
    bool merge;  // a later write may go behind it
};

// Lock order: fds_lock, fd->poll_lock, poll->lock, lock (a poll looks at the
// pipe with its own lock held). The locks of two pipes go by address.
struct pipe {
    lock_t lock;
    cond_t readable, writable;
    // How many threads sleep on each: a broadcast to nobody is not free.
    unsigned readable_sleepers, writable_sleepers;
    // A ring of ring_size slots, a power of two: used of them from first on,
    // then those reserved for a splice under way. At most limit are filled,
    // save by pipe_feed_stop.
    struct pipe_slot *ring;
    unsigned ring_size, first, used, reserved, limit;
    // A splice holds the front (what it copied out is not removed yet) or
    // the back (it has not brought yet what it reserved room for).
    bool taking, giving;
    unsigned readers, writers; // open file descriptions
    unsigned refs;             // those and the O_PATH ones
    // Pages that were read, for the next writes: a page that one thread
    // allocates and another frees again costs more than the bytes in it. With
    // those in the ring they are at most limit + 1, and a reader that goes to
    // sleep on the empty pipe leaves one.
    struct pipe_page *spares;
    unsigned spares_count;
    struct statbuf stat;

    lock_t fds_lock;
    struct list fds;
};

static unsigned accmode(int flags) {
    return flags & O_ACCMODE_;
}
static bool reads(struct fd *fd) {
    return !(fd->flags & O_PATH_) && accmode(fd->flags) != O_WRONLY_;
}
static bool writes(struct fd *fd) {
    return !(fd->flags & O_PATH_) && accmode(fd->flags) != O_RDONLY_;
}

static bool may_exceed_limits(void) {
    return current == NULL || (task_cap_effective(current) >> CAP_SYS_RESOURCE_ & 1);
}

// Linux's round_pipe_size; 0 for a size past 2 GiB.
static unsigned slots_for(unsigned size) {
    if (size > 1u << 31)
        return 0;
    unsigned slots = 1;
    while ((uint64_t) slots * PIPE_PAGE_ < size)
        slots *= 2;
    return slots;
}

static struct pipe_slot *slot_at(struct pipe *pipe, unsigned i) {
    return &pipe->ring[(pipe->first + i) & (pipe->ring_size - 1)];
}

static bool has_room(struct pipe *pipe) {
    return pipe->used + pipe->reserved < pipe->limit;
}

static struct pipe_page *page_spare(struct pipe *pipe) {
    struct pipe_page *page = pipe->spares;
    if (page != NULL) {
        pipe->spares = page->next;
        pipe->spares_count--;
        atomic_init(&page->refs, 1);
    }
    return page;
}

static struct pipe_page *page_alloc(void) {
    struct pipe_page *page = malloc(sizeof(*page));
    if (page != NULL)
        atomic_init(&page->refs, 1);
    return page;
}

static struct pipe_page *page_new(struct pipe *pipe) {
    struct pipe_page *page = page_spare(pipe);
    return page != NULL ? page : page_alloc();
}

static void spares_trim(struct pipe *pipe, unsigned keep) {
    while (pipe->spares_count > keep)
        free(page_spare(pipe));
}

// Frees the spare pages that are too many beside those in the ring.
static void spares_fit(struct pipe *pipe) {
    unsigned held = pipe->used + pipe->reserved;
    spares_trim(pipe, held > pipe->limit ? 0 : pipe->limit + 1 - held);
}

static void page_put(struct pipe *pipe, struct pipe_page *page) {
    if (atomic_fetch_sub(&page->refs, 1) != 1)
        return;
    page->next = pipe->spares;
    pipe->spares = page;
    pipe->spares_count++;
    spares_fit(pipe);
}

static void slot_drop_first(struct pipe *pipe) {
    page_put(pipe, slot_at(pipe, 0)->page);
    pipe->first = (pipe->first + 1) & (pipe->ring_size - 1);
    pipe->used--;
}

// Gives the ring room for size slots; those in it keep their order.
static bool ring_resize(struct pipe *pipe, unsigned size) {
    struct pipe_slot *ring = calloc(size, sizeof(*ring));
    if (ring == NULL)
        return false;
    for (unsigned i = 0; i < pipe->used + pipe->reserved; i++)
        ring[i] = *slot_at(pipe, i);
    free(pipe->ring);
    pipe->ring = ring;
    pipe->ring_size = size;
    pipe->first = 0;
    return true;
}

// Counts more slots. With soft, not past pipe-user-pages-soft.
static int slots_take(int more, int pipes, bool soft) {
    int err = 0;
    lock(&slots_lock);
    if (soft && more > 0 && pipe_pages_soft != 0 && slots_total + more > pipe_pages_soft)
        err = _EPERM;
    else if (more > 0 && slots_total + pipes_total + more + pipes > PIPE_SLOTS_ALL)
        err = _ENOMEM;
    if (err == 0) {
        slots_total += more;
        pipes_total += pipes;
    }
    unlock(&slots_lock);
    return err;
}

static struct pipe *pipe_new(void) {
    unsigned slots = PIPE_SLOTS_DEFAULT;
    unsigned most = slots_for((unsigned) pipe_size_max);
    if (slots > most && !may_exceed_limits())
        slots = most;
    // Linux spares root this; here everyone's pipes are memory of the app.
    if (slots <= PIPE_SLOTS_FEW || slots_take((int) slots, 1, true) < 0) {
        if (slots > PIPE_SLOTS_FEW)
            slots = PIPE_SLOTS_FEW;
        if (slots_take((int) slots, 1, false) < 0)
            return ERR_PTR(_ENFILE);
    }
    struct pipe *pipe = calloc(1, sizeof(*pipe));
    if (pipe == NULL) {
        slots_take(-(int) slots, -1, false);
        return ERR_PTR(_ENOMEM);
    }
    pipe->ring = calloc(slots, sizeof(*pipe->ring));
    if (pipe->ring == NULL) {
        free(pipe);
        slots_take(-(int) slots, -1, false);
        return ERR_PTR(_ENOMEM);
    }
    pipe->ring_size = pipe->limit = slots;
    lock_init(&pipe->lock);
    lock_init(&pipe->fds_lock);
    cond_init(&pipe->readable);
    cond_init(&pipe->writable);
    list_init(&pipe->fds);
    struct timespec now = timespec_now(CLOCK_REALTIME);
    pipe->stat = (struct statbuf) {
        .dev = dev_make(0, 14),
        .inode = ++pipe_inode_last,
        .mode = S_IFIFO | 0600,
        .nlink = 1,
        .uid = current->fsuid,
        .gid = current->fsgid,
        .blksize = PIPE_PAGE_,
        .atime = now.tv_sec, .atime_nsec = now.tv_nsec,
        .mtime = now.tv_sec, .mtime_nsec = now.tv_nsec,
        .ctime = now.tv_sec, .ctime_nsec = now.tv_nsec,
    };
    return pipe;
}

static void pipe_free(struct pipe *pipe) {
    while (pipe->used > 0)
        slot_drop_first(pipe);
    spares_trim(pipe, 0);
    free(pipe->ring);
    slots_take(-(int) pipe->limit, -1, false);
    cond_destroy(&pipe->readable);
    cond_destroy(&pipe->writable);
    pthread_mutex_destroy(&pipe->lock.m);
    pthread_mutex_destroy(&pipe->fds_lock.m);
    free(pipe);
}

// A description of the pipe with the access in flags. NULL without memory.
static struct fd *pipe_fd_new(struct pipe *pipe, int flags) {
    struct fd *fd = adhoc_fd_create(&pipe_fdops);
    if (fd == NULL)
        return NULL;
    fd->real_fd = -1;
    fd->type = S_IFIFO;
    fd->flags = flags;
    fd->stat = pipe->stat;
    fd->pipe.pipe = pipe;
    lock(&pipe->lock);
    pipe->refs++;
    pipe->readers += reads(fd);
    pipe->writers += writes(fd);
    unlock(&pipe->lock);
    lock(&pipe->fds_lock);
    list_add(&pipe->fds, &fd->pipe.link);
    unlock(&pipe->fds_lock);
    return fd;
}

// Tells the polls that watch the pipe. The caller holds a description of it
// and none of its locks, and has changed the pipe under pipe->lock before.
//
// That makes it safe to look at a description's polls without its poll_lock,
// and to pass over one that has none: a poll goes on that list before it first
// asks the pipe (pipe_poll, under the same pipe->lock). If it asked before the
// change, its place on the list is seen here; if after, it has seen the
// change.
static void pipe_tell(struct pipe *pipe, int events) {
    struct fd *fd;
    lock(&pipe->fds_lock);
    list_for_each_entry(&pipe->fds, fd, pipe.link) {
        int about = 0;
        if (reads(fd))
            about |= events & (POLL_READ | POLL_HUP);
        if (writes(fd))
            about |= events & (POLL_WRITE | POLL_ERR);
        if (about != 0 && (fd->async != NULL ||
                    __atomic_load_n(&fd->poll_fds.next, __ATOMIC_RELAXED) != &fd->poll_fds))
            poll_wakeup(fd, about);
    }
    unlock(&pipe->fds_lock);
}

// What a change under pipe->lock asks for once the lock is free: a thread
// woken with it still held would only wait again, for the lock. The sleepers
// are counted under the lock, and one that comes later sees the change.
struct pipe_news {
    bool readers, writers; // that sleep
    int events;            // for the polls
};
static void news_readable(struct pipe *pipe, struct pipe_news *news) {
    news->readers |= pipe->readable_sleepers > 0;
    news->events |= POLL_READ;
}
static void news_writable(struct pipe *pipe, struct pipe_news *news) {
    news->writers |= pipe->writable_sleepers > 0;
    news->events |= POLL_WRITE;
}
static void news_send(struct pipe *pipe, struct pipe_news *news) {
    if (news->readers)
        notify(&pipe->readable);
    if (news->writers)
        notify(&pipe->writable);
    if (news->events != 0)
        pipe_tell(pipe, news->events);
    *news = (struct pipe_news) {};
}

static ssize_t broken_pipe(void) {
    if (current != NULL)
        send_signal(current, SIGPIPE_, SIGINFO_NIL);
    return _EPIPE;
}

// Takes the pipe's lock for a read, a write or a poll. The other side has it
// for less time than a sleep on it takes, unless that thread is itself not
// running: so a few tries first, about a microsecond.
static void pipe_lock(struct pipe *pipe) {
    for (int i = 0; i < 40; i++) {
        if (trylock(&pipe->lock) == 0)
            return;
        spin_pause();
    }
    lock(&pipe->lock);
}

// The first step of a wait on cond: a short one that does not sleep. The
// caller looks again and then sleeps, as the lock was free meanwhile. Not with
// a signal pending: the sleep sees that and ends, but a thread whose partner
// is quick each time would never come to it.
static bool wait_spin(struct pipe *pipe, cond_t *cond) {
    if (current != NULL && (current->sighand == NULL || task_signal_pending(current)))
        return true;
    unsigned long seen = __atomic_load_n(&cond->notified, __ATOMIC_RELAXED);
    unlock(&pipe->lock);
    spin_for_notify(cond, seen);
    pipe_lock(pipe);
    return true;
}

// The waits below are entered and left with the pipe's lock held. Until
// there is something to take: 1, or 0 at the end of file. As on Linux, what
// came together with a signal goes before the signal.
static int wait_readable(struct pipe *pipe, bool nonblock) {
    int err = nonblock ? _EAGAIN : 0;
    bool spun = false;
    while (pipe->taking || pipe->used == 0) {
        if (pipe->used == 0 && pipe->writers == 0)
            return 0;
        if (err < 0)
            return err;
        if (pipe->used == 0)
            spares_trim(pipe, 1);
        pipe->readable_sleepers++;
        if (!spun)
            spun = wait_spin(pipe, &pipe->readable);
        else
            err = wait_for(&pipe->readable, &pipe->lock, NULL);
        pipe->readable_sleepers--;
    }
    return 1;
}

// Until a slot is free: 0. The caller sends the signal that goes with EPIPE,
// once it has dropped the lock.
static int wait_writable(struct pipe *pipe, bool nonblock) {
    int err = nonblock ? _EAGAIN : 0;
    bool spun = false;
    for (;;) {
        if (pipe->readers == 0)
            return _EPIPE;
        if (!pipe->giving && has_room(pipe))
            return 0;
        if (err < 0)
            return err;
        pipe->writable_sleepers++;
        if (!spun)
            spun = wait_spin(pipe, &pipe->writable);
        else
            err = wait_for(&pipe->writable, &pipe->lock, NULL);
        pipe->writable_sleepers--;
    }
}

// From this many bytes of a page on, they are copied without the pipe's lock,
// or the other side would wait for the copy. Fewer are quicker copied than
// the lock taken again.
#define PIPE_COPY_UNLOCKED 1024
// The pages a call has out of the pipe at a time.
#define PIPE_BATCH 16

static ssize_t pipe_read(struct fd *fd, void *buf, size_t size) {
    struct pipe *pipe = fd->pipe.pipe;
    if (!reads(fd))
        return _EBADF;
    if (size == 0)
        return 0;
    pipe_lock(pipe);
    int ready = wait_readable(pipe, fd->flags & O_NONBLOCK_);
    if (ready <= 0) {
        unlock(&pipe->lock);
        return ready;
    }
    bool was_full = !has_room(pipe);
    // Slots taken out of the ring whole, with where their bytes go.
    struct { struct pipe_page *page; char *to; unsigned offset, len; } out[PIPE_BATCH];
    unsigned outs = 0;
    size_t done = 0;
    while (done < size && pipe->used > 0) {
        struct pipe_slot *slot = slot_at(pipe, 0);
        size_t n = size - done < slot->len ? size - done : slot->len;
        bool packet = slot->packet;
        if (n >= PIPE_COPY_UNLOCKED && (packet || n == slot->len) && outs < PIPE_BATCH) {
            out[outs].page = slot->page;
            out[outs].to = (char *) buf + done;
            out[outs].offset = slot->offset;
            out[outs++].len = n;
            pipe->first = (pipe->first + 1) & (pipe->ring_size - 1);
            pipe->used--;
        } else {
            memcpy((char *) buf + done, slot->page->data + slot->offset, n);
            slot->offset += n;
            slot->len -= n;
            if (packet || slot->len == 0)
                slot_drop_first(pipe);
        }
        done += n;
        if (packet)
            break;
    }
    struct pipe_news news = {};
    if (was_full && has_room(pipe))
        news_writable(pipe, &news);
    unlock(&pipe->lock);
    news_send(pipe, &news);
    if (outs > 0) {
        for (unsigned i = 0; i < outs; i++)
            memcpy(out[i].to, out[i].page->data + out[i].offset, out[i].len);
        pipe_lock(pipe);
        for (unsigned i = 0; i < outs; i++)
            page_put(pipe, out[i].page);
        unlock(&pipe->lock);
    }
    return done;
}

static ssize_t pipe_write(struct fd *fd, const void *buf, size_t size) {
    struct pipe *pipe = fd->pipe.pipe;
    if (!writes(fd))
        return _EBADF;
    if (size == 0)
        return 0;
    int flags = fd->flags;
    size_t done = 0;
    ssize_t err = 0;
    struct pipe_news news = {}; // written, and the readers not told yet
    // Pages with the next bytes, not in the pipe yet.
    struct pipe_page *pages[PIPE_BATCH];
    unsigned filled = 0, placed = 0;
    pipe_lock(pipe);
    unsigned part = size % PIPE_PAGE_;
    if (part != 0 && pipe->readers != 0 && !pipe->giving && pipe->used > 0) {
        struct pipe_slot *last = slot_at(pipe, pipe->used - 1);
        if (last->merge && last->offset + last->len + part <= PIPE_PAGE_) {
            memcpy(last->page->data + last->offset + last->len, buf, part);
            last->len += part;
            done = part;
            news_readable(pipe, &news);
        }
    }
    while (done < size) {
        size_t left = size - done;
        if (pipe->readers != 0 && !pipe->giving && has_room(pipe)) {
            if (placed < filled) {
                unsigned n = left < PIPE_PAGE_ ? left : PIPE_PAGE_;
                *slot_at(pipe, pipe->used++) = (struct pipe_slot) {
                    .page = pages[placed++], .len = n,
                    .packet = flags & O_DIRECT_, .merge = !(flags & O_DIRECT_),
                };
                spares_fit(pipe);
                done += n;
                news_readable(pipe, &news);
                continue;
            }
            unsigned want = (left + PIPE_PAGE_ - 1) / PIPE_PAGE_;
            if (want > pipe->limit - pipe->used - pipe->reserved)
                want = pipe->limit - pipe->used - pipe->reserved;
            if (want > PIPE_BATCH)
                want = PIPE_BATCH;
            placed = filled = 0;
            bool unlocked = left >= PIPE_COPY_UNLOCKED;
            unsigned got = 0;
            while (got < want && (pages[got] = page_spare(pipe)) != NULL)
                got++;
            if (unlocked) {
                unlock(&pipe->lock);
                news_send(pipe, &news);
            }
            while (got < want && (pages[got] = page_alloc()) != NULL)
                got++;
            for (; filled < got; filled++) {
                size_t at = (size_t) filled * PIPE_PAGE_;
                memcpy(pages[filled]->data, (const char *) buf + done + at, left - at < PIPE_PAGE_ ? left - at : PIPE_PAGE_);
            }
            if (unlocked)
                pipe_lock(pipe);
            if (filled == 0) {
                err = _ENOMEM;
                break;
            }
            continue;
        }
        if (news.events != 0 && pipe->readers != 0 && !(flags & O_NONBLOCK_)) {
            // Before the wait, or nobody would make room.
            unlock(&pipe->lock);
            news_send(pipe, &news);
            pipe_lock(pipe);
            continue;
        }
        err = wait_writable(pipe, flags & O_NONBLOCK_);
        if (err < 0)
            break;
    }
    while (placed < filled)
        page_put(pipe, pages[placed++]);
    unlock(&pipe->lock);
    news_send(pipe, &news);
    // As on Linux, the signal comes also after a part was written.
    if (err == _EPIPE)
        broken_pipe();
    return done > 0 ? (ssize_t) done : err;
}

static int pipe_poll(struct fd *fd) {
    struct pipe *pipe = fd->pipe.pipe;
    int types = 0;
    pipe_lock(pipe);
    if (reads(fd)) {
        // What a splice holds cannot be read now; its end tells.
        if (pipe->used > 0 && !pipe->taking)
            types |= POLL_READ;
        if (pipe->writers == 0)
            types |= POLL_HUP;
    }
    if (writes(fd)) {
        if (has_room(pipe) && !pipe->giving)
            types |= POLL_WRITE;
        if (pipe->readers == 0)
            types |= POLL_ERR;
    }
    unlock(&pipe->lock);
    return types;
}

static ssize_t pipe_ioctl_size(int cmd) {
    return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1;
}

static int pipe_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    struct pipe *pipe = fd->pipe.pipe;
    dword_t bytes = 0;
    lock(&pipe->lock);
    for (unsigned i = 0; i < pipe->used; i++)
        bytes += slot_at(pipe, i)->len;
    unlock(&pipe->lock);
    *(dword_t *) arg = bytes;
    return 0;
}

#define PIPE_SETTABLE_FLAGS (O_APPEND_ | O_NONBLOCK_ | O_DIRECT_)
static int pipe_setflags(struct fd *fd, dword_t flags) {
    fd->flags = (fd->flags & ~PIPE_SETTABLE_FLAGS) | (flags & PIPE_SETTABLE_FLAGS);
    return 0;
}

static int pipe_close(struct fd *fd) {
    struct pipe *pipe = fd->pipe.pipe;
    lock(&pipe->fds_lock);
    list_remove(&fd->pipe.link);
    unlock(&pipe->fds_lock);
    int events = 0;
    lock(&pipe->lock);
    if (reads(fd) && --pipe->readers == 0) {
        events |= POLL_WRITE | POLL_ERR;
        notify(&pipe->writable);
    }
    if (writes(fd) && --pipe->writers == 0) {
        events |= POLL_READ | POLL_HUP;
        notify(&pipe->readable);
    }
    // Only named by O_PATH descriptors, if at all: what is in it is gone.
    if (pipe->readers == 0 && pipe->writers == 0)
        while (pipe->used > 0)
            slot_drop_first(pipe);
    unlock(&pipe->lock);
    if (events != 0)
        pipe_tell(pipe, events);
    // Only now: until here the reference kept the pipe for pipe_tell.
    lock(&pipe->lock);
    bool last = --pipe->refs == 0;
    unlock(&pipe->lock);
    if (last)
        pipe_free(pipe);
    return 0;
}

const struct fd_ops pipe_fdops = {
    .read = pipe_read,
    .write = pipe_write,
    .poll = pipe_poll,
    .ioctl_size = pipe_ioctl_size,
    .ioctl = pipe_ioctl,
    .setflags = pipe_setflags,
    .close = pipe_close,
};

struct fd *pipe_reopen(struct fd *old, int flags) {
    struct pipe *pipe = old->pipe.pipe;
    if (flags & O_PATH_) {
        if (flags & O_DIRECTORY_)
            return ERR_PTR(_ENOTDIR);
        struct fd *named = pipe_fd_new(pipe, O_PATH_);
        return named == NULL ? ERR_PTR(_ENOMEM) : named;
    }
    if (accmode(flags) == (O_WRONLY_ | O_RDWR_))
        return ERR_PTR(_EINVAL);
    if ((flags & O_CREAT_) && (flags & O_EXCL_))
        return ERR_PTR(_EEXIST);
    if (flags & O_DIRECTORY_)
        return ERR_PTR(flags & O_CREAT_ ? _EINVAL : _ENOTDIR);
    struct statbuf stat;
    pipe_get_stat(pipe, &stat);
    int err = access_check(&stat, (accmode(flags) != O_WRONLY_ ? AC_R : 0) | (accmode(flags) != O_RDONLY_ ? AC_W : 0));
    if (err < 0)
        return ERR_PTR(err);
    if ((flags & O_NOATIME_) && !fs_superuser() && current->fsuid != stat.uid)
        return ERR_PTR(_EPERM);
    struct fd *fd = pipe_fd_new(pipe,
            flags & ~(O_CREAT_ | O_EXCL_ | O_NOCTTY_ | O_TRUNC_ | O_CLOEXEC_ | O_NOFOLLOW_));
    return fd == NULL ? ERR_PTR(_ENOMEM) : fd;
}

void pipe_get_stat(struct pipe *pipe, struct statbuf *stat) {
    lock(&pipe->lock);
    *stat = pipe->stat;
    unlock(&pipe->lock);
}

void pipe_set_stat(struct pipe *pipe, const struct statbuf *stat) {
    lock(&pipe->lock);
    pipe->stat = *stat;
    unlock(&pipe->lock);
}

int pipe_get_capacity(struct pipe *pipe) {
    // Without the lock: each read asks this, and would get in the way of the
    // writer. The size may change a moment later in any case.
    return (int) (__atomic_load_n(&pipe->limit, __ATOMIC_RELAXED) * PIPE_PAGE_);
}

int pipe_set_capacity(struct pipe *pipe, dword_t size) {
    unsigned slots = slots_for(size);
    if (slots == 0)
        return _EINVAL;
    bool exempt = may_exceed_limits();
    lock(&pipe->lock);
    int err = 0;
    int more = (int) slots - (int) pipe->limit;
    if (more > 0) {
        if (!exempt && slots > slots_for((unsigned) pipe_size_max))
            err = _EPERM;
        else if (slots > PIPE_SLOTS_ALL)
            err = _ENOMEM;
    }
    if (err == 0 && pipe->used + pipe->reserved > slots)
        err = _EBUSY;
    if (err == 0)
        err = slots_take(more, 0, !exempt);
    if (err == 0 && !ring_resize(pipe, slots)) {
        slots_take(-more, 0, false);
        err = _ENOMEM;
    }
    if (err < 0) {
        unlock(&pipe->lock);
        return err;
    }
    __atomic_store_n(&pipe->limit, slots, __ATOMIC_RELAXED);
    spares_fit(pipe);
    if (more > 0)
        notify(&pipe->writable);
    unlock(&pipe->lock);
    // Any change of size is news to an edge-triggered epoll, as on Linux.
    pipe_tell(pipe, POLL_WRITE);
    return (int) (slots * PIPE_PAGE_);
}

bool pipe_readers_gone(struct fd *fd) {
    struct pipe *pipe = fd->pipe.pipe;
    lock(&pipe->lock);
    bool gone = pipe->readers == 0;
    unlock(&pipe->lock);
    return gone;
}

// --- For splice, tee and vmsplice ---

ssize_t pipe_take_begin(struct pipe *pipe, bool nonblock, void *buf, size_t size) {
    lock(&pipe->lock);
    int ready = wait_readable(pipe, nonblock);
    if (ready <= 0) {
        unlock(&pipe->lock);
        return ready;
    }
    size_t done = 0;
    for (unsigned i = 0; i < pipe->used && done < size; i++) {
        struct pipe_slot *slot = slot_at(pipe, i);
        size_t n = size - done < slot->len ? size - done : slot->len;
        memcpy((char *) buf + done, slot->page->data + slot->offset, n);
        done += n;
    }
    pipe->taking = true;
    unlock(&pipe->lock);
    return done;
}

void pipe_take_end(struct pipe *pipe, size_t count) {
    lock(&pipe->lock);
    bool was_full = !has_room(pipe);
    while (count > 0) {
        struct pipe_slot *slot = slot_at(pipe, 0);
        unsigned n = count < slot->len ? count : slot->len;
        slot->offset += n;
        slot->len -= n;
        count -= n;
        if (slot->len == 0)
            slot_drop_first(pipe);
    }
    pipe->taking = false;
    notify(&pipe->readable);
    int events = pipe->used > 0 ? POLL_READ : 0;
    if (was_full && has_room(pipe)) {
        notify(&pipe->writable);
        events |= POLL_WRITE;
    }
    unlock(&pipe->lock);
    if (events != 0)
        pipe_tell(pipe, events);
}

ssize_t pipe_give_begin(struct pipe *pipe, bool nonblock, size_t size) {
    lock(&pipe->lock);
    int err = wait_writable(pipe, nonblock);
    if (err < 0) {
        unlock(&pipe->lock);
        return err == _EPIPE ? broken_pipe() : err;
    }
    // The pages come first: what is then read from a socket has a place.
    size_t room = 0;
    while (room < size && has_room(pipe)) {
        struct pipe_page *page = page_new(pipe);
        if (page == NULL)
            break;
        *slot_at(pipe, pipe->used + pipe->reserved) = (struct pipe_slot) {.page = page};
        pipe->reserved++;
        spares_fit(pipe);
        room += PIPE_PAGE_;
    }
    pipe->giving = room > 0;
    unlock(&pipe->lock);
    if (room == 0)
        return _ENOMEM;
    return room < size ? room : size;
}

void pipe_give_end(struct pipe *pipe, const void *buf, size_t count) {
    lock(&pipe->lock);
    bool news = count > 0;
    size_t done = 0;
    while (done < count) {
        struct pipe_slot *slot = slot_at(pipe, pipe->used);
        slot->len = count - done < PIPE_PAGE_ ? count - done : PIPE_PAGE_;
        memcpy(slot->page->data, (const char *) buf + done, slot->len);
        done += slot->len;
        pipe->used++;
        pipe->reserved--;
    }
    while (pipe->reserved > 0)
        page_put(pipe, slot_at(pipe, pipe->used + --pipe->reserved)->page);
    pipe->giving = false;
    int events = has_room(pipe) ? POLL_WRITE : 0;
    notify(&pipe->writable);
    if (news) {
        notify(&pipe->readable);
        events |= POLL_READ;
    }
    unlock(&pipe->lock);
    if (events != 0)
        pipe_tell(pipe, events);
}

static void lock_both(struct pipe *a, struct pipe *b) {
    lock(a < b ? &a->lock : &b->lock);
    lock(a < b ? &b->lock : &a->lock);
}

// With both pipes locked, one with data and one with room. Nothing leaves
// the first pipe that is not in the second one.
static size_t move_slots(struct pipe *in, struct pipe *out, size_t size, bool keep) {
    size_t done = 0;
    unsigned i = 0;
    while (done < size && i < in->used && has_room(out)) {
        struct pipe_slot *from = slot_at(in, i);
        struct pipe_slot to = *from;
        // The page may have two owners now: only the first writes behind.
        to.merge = false;
        if (to.len > size - done)
            to.len = size - done;
        atomic_fetch_add(&to.page->refs, 1);
        *slot_at(out, out->used++) = to;
        spares_fit(out);
        done += to.len;
        if (keep) {
            i++;
            continue;
        }
        from->offset += to.len;
        from->len -= to.len;
        if (from->len == 0)
            slot_drop_first(in);
    }
    return done;
}

ssize_t pipe_to_pipe(struct pipe *in, struct pipe *out, size_t size, bool nonblock, bool keep) {
    for (;;) {
        // One pipe at a time while waiting, so that neither is held up by
        // the other.
        lock(&in->lock);
        int ready = wait_readable(in, nonblock);
        unlock(&in->lock);
        if (ready < 0)
            return ready;
        // Also at the end of the input: a full output, or one without a
        // reader, comes first.
        lock(&out->lock);
        int err = wait_writable(out, nonblock);
        unlock(&out->lock);
        if (err < 0)
            return err == _EPIPE ? broken_pipe() : err;
        if (ready == 0)
            return 0;

        lock_both(in, out);
        // Someone else may have been quicker at either.
        bool go = !in->taking && in->used > 0 && !out->giving && has_room(out) && out->readers > 0;
        size_t done = 0;
        bool freed = false;
        if (go) {
            bool was_full = !has_room(in);
            done = move_slots(in, out, size, keep);
            freed = was_full && has_room(in);
            notify(&out->readable);
            if (freed)
                notify(&in->writable);
        }
        unlock(&in->lock);
        unlock(&out->lock);
        if (go) {
            pipe_tell(out, POLL_READ);
            if (freed)
                pipe_tell(in, POLL_WRITE);
            return done;
        }
    }
}

// --- The standard input of a native program ---

struct pipe_feed {
    struct fd *fd;
    int host[2];
    pthread_t thread;
    bool stop; // under the pipe's lock
};

#define FEED_CHUNK 4096

static bool feed_stopped(struct pipe_feed *feed) {
    struct pipe *pipe = feed->fd->pipe.pipe;
    lock(&pipe->lock);
    bool stop = feed->stop;
    unlock(&pipe->lock);
    return stop;
}

static void sleep_readable(struct pipe *pipe, struct timespec *timeout) {
    pipe->readable_sleepers++;
    wait_for_ignore_signals(&pipe->readable, &pipe->lock, timeout);
    pipe->readable_sleepers--;
}

static void *feed_thread(void *arg) {
    struct pipe_feed *feed = arg;
    struct pipe *pipe = feed->fd->pipe.pipe;
    char buf[FEED_CHUNK];
    for (;;) {
        // Room in the host's pipe first: nothing is taken that has to wait.
        struct pollfd room = {.fd = feed->host[1], .events = POLLOUT};
        int ready = poll(&room, 1, 1000);
        if (feed_stopped(feed))
            break;
        if (ready == 0 || (ready < 0 && errno == EINTR))
            continue;
        if (ready < 0 || (room.revents & (POLLERR | POLLHUP | POLLNVAL)))
            break;
        lock(&pipe->lock);
        while (!feed->stop && (pipe->taking || (pipe->used == 0 && pipe->writers > 0)))
            sleep_readable(pipe, NULL);
        bool stop = feed->stop;
        unlock(&pipe->lock);
        if (stop)
            break;
        ssize_t n = pipe_take_begin(pipe, true, buf, sizeof(buf));
        if (n == _EAGAIN)
            continue; // someone else took it
        if (n <= 0)
            break; // the end of the file
        ssize_t written = write(feed->host[1], buf, (size_t) n);
        int error = errno;
        pipe_take_end(pipe, written > 0 ? (size_t) written : 0);
        if (written < 0 && error != EAGAIN && error != EINTR)
            break;
        // Too little room for a whole write, which the host does not say.
        if (written < 0)
            usleep(1000);
    }
    close(feed->host[1]);
    return NULL;
}

struct pipe_feed *pipe_feed_start(struct fd *fd, int *host_fd, int *err) {
    if (!reads(fd)) {
        *err = _EBADF;
        return NULL;
    }
    struct pipe_feed *feed = malloc(sizeof(*feed));
    if (feed == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    *feed = (struct pipe_feed) {.fd = fd};
    if (pipe(feed->host) < 0) {
        *err = err_map(errno);
        free(feed);
        return NULL;
    }
    for (int i = 0; i < 2; i++)
        fcntl(feed->host[i], F_SETFD, FD_CLOEXEC);
    fcntl(feed->host[1], F_SETFL, O_NONBLOCK);
    fd_retain(fd);
    int failed = pthread_create(&feed->thread, NULL, feed_thread, feed);
    if (failed != 0) {
        *err = err_map(failed);
        close(feed->host[0]);
        close(feed->host[1]);
        fd_close(fd);
        free(feed);
        return NULL;
    }
    *host_fd = feed->host[0];
    return feed;
}

// Reads what is left in the host's pipe behind the *size bytes in *data.
static void feed_drain(struct pipe_feed *feed, char **data, size_t *size) {
    for (;;) {
        char *more = realloc(*data, *size + FEED_CHUNK);
        if (more == NULL)
            return;
        *data = more;
        ssize_t n = read(feed->host[0], *data + *size, FEED_CHUNK);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        *size += (size_t) n;
    }
}

// Puts data at the front, over the limit if need be.
static void pipe_put_back(struct pipe *pipe, const char *data, size_t size) {
    lock(&pipe->lock);
    while (pipe->taking) {
        // Whoever takes may wait for long: a program that is killed leaves
        // its data behind.
        struct timespec slice = {.tv_nsec = 100000000};
        sleep_readable(pipe, &slice);
        if (!pipe->taking)
            break;
        unlock(&pipe->lock);
        if (signal_fatal_pending())
            return;
        lock(&pipe->lock);
    }
    unsigned slots = (size + PIPE_PAGE_ - 1) / PIPE_PAGE_;
    unsigned ring = pipe->ring_size;
    while (ring < pipe->used + pipe->reserved + slots)
        ring *= 2;
    if (ring != pipe->ring_size && !ring_resize(pipe, ring))
        slots = 0;
    while (slots-- > 0) {
        struct pipe_page *page = page_new(pipe);
        if (page == NULL)
            break;
        size_t start = (size_t) slots * PIPE_PAGE_;
        unsigned n = size - start < PIPE_PAGE_ ? size - start : PIPE_PAGE_;
        memcpy(page->data, data + start, n);
        pipe->first = (pipe->first - 1) & (pipe->ring_size - 1);
        pipe->used++;
        *slot_at(pipe, 0) = (struct pipe_slot) {.page = page, .len = n};
    }
    notify(&pipe->readable);
    unlock(&pipe->lock);
    pipe_tell(pipe, POLL_READ);
}

void pipe_feed_stop(struct pipe_feed *feed) {
    struct pipe *pipe = feed->fd->pipe.pipe;
    lock(&pipe->lock);
    feed->stop = true;
    notify(&pipe->readable);
    unlock(&pipe->lock);
    // Emptying the host's pipe also wakes the thread if it waits for room.
    char *data = NULL;
    size_t size = 0;
    fcntl(feed->host[0], F_SETFL, O_NONBLOCK);
    feed_drain(feed, &data, &size);
    pthread_join(feed->thread, NULL);
    feed_drain(feed, &data, &size);
    if (size > 0)
        pipe_put_back(pipe, data, size);
    free(data);
    close(feed->host[0]);
    fd_close(feed->fd);
    free(feed);
}

// --- The system calls ---

int_t sys_pipe2(addr_t pipe_addr, int_t flags) {
    STRACE("pipe2(%#x, %#x)", pipe_addr, flags);
    if (flags & ~(O_CLOEXEC_|O_NONBLOCK_|O_DIRECT_))
        return _EINVAL;

    struct pipe *pipe = pipe_new();
    if (IS_ERR(pipe))
        return PTR_ERR(pipe);
    int keep = flags & (O_NONBLOCK_ | O_DIRECT_);
    struct fd *ends[2];
    ends[0] = pipe_fd_new(pipe, O_RDONLY_ | (flags & O_NONBLOCK_)); // packets are the writer's
    if (ends[0] == NULL) {
        pipe_free(pipe);
        return _ENOMEM;
    }
    ends[1] = pipe_fd_new(pipe, O_WRONLY_ | keep);
    if (ends[1] == NULL) {
        fd_close(ends[0]);
        return _ENOMEM;
    }
    int fp[2];
    int err;
    struct fd_install_token tokens[2] = {};
    err = fp[0] = f_install_owned(fd_retain(ends[0]), flags & O_CLOEXEC_, &tokens[0]);
    if (fp[0] < 0) goto out_refs;
    err = fp[1] = f_install_owned(fd_retain(ends[1]), flags & O_CLOEXEC_, &tokens[1]);
    if (fp[1] < 0) goto close_fake_0;
    err = _EFAULT;
    if (user_put(pipe_addr, fp)) goto close_fake_1;
    STRACE(" [%d %d]", fp[0], fp[1]);
    err = 0;
    goto out_refs;
close_fake_1:
    f_uninstall(&tokens[1]);
close_fake_0:
    f_uninstall(&tokens[0]);
out_refs:
    f_install_release(&tokens[0]);
    f_install_release(&tokens[1]);
    fd_close(ends[0]); fd_close(ends[1]);
    return err;
}

int_t sys_pipe(addr_t pipe_addr) {
    return sys_pipe2(pipe_addr, 0);
}
