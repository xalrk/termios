#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "fs/poll.h"
#include "fs/real.h"
#include "fs/sock.h"

// splice, tee and vmsplice. The bytes are copied, which a program cannot
// tell from Linux's moving of pages. What it can tell is what happens when
// the second half of a move fails: here nothing leaves a pipe before it is
// where it was going (pipe_take_begin and pipe_take_end), and nothing is read
// from a file or socket before the pipe has the room for it (pipe_give_begin).

#define SPLICE_F_NONBLOCK_ 2
#define SPLICE_F_ALL_ 15 // MOVE, NONBLOCK, MORE and GIFT

#define SPLICE_CHUNK (64u << 10)
// The most one call moves between a pipe and something else.
#define SPLICE_MAX_ 0x7ffff000u

// The access mode and status flags of a file. The host may keep the status
// flags; the access a file was opened by path with is in the descriptor.
static int splice_flags(struct fd *fd) {
    int flags = fd_getflags(fd);
    if (flags < 0)
        flags = 0;
    if (fd_pipe(fd) != NULL || !is_adhoc_fd(fd))
        return (flags & ~O_ACCMODE_) | (fd->flags & O_ACCMODE_);
    // The app's standard input or output, or else a socket, an eventfd and
    // their like, which are read and written alike.
    return fd->ops == &realfs_fdops ? flags : flags | O_RDWR_;
}

static bool may_read(struct fd *fd) {
    return (splice_flags(fd) & O_ACCMODE_) != O_WRONLY_;
}
static bool may_write(struct fd *fd) {
    return (splice_flags(fd) & O_ACCMODE_) != O_RDONLY_;
}

static mode_t_ splice_type(struct fd *fd) {
    return fd->type != 0 ? fd->type : fd->stat.mode & S_IFMT;
}

// What Linux can splice besides pipes: files, devices, terminals and
// sockets, not directories, nor epoll, eventfd and their like.
static bool can_splice(struct fd *fd) {
    if (fd->ops == &socket_fdops)
        return true;
    if (fd_pipe(fd) != NULL || fd_is_host_pipe(fd))
        return false;
    mode_t_ type = splice_type(fd);
    return S_ISREG(type) || S_ISBLK(type) || S_ISCHR(type);
}

// Whether the file has positions to read or write at.
static bool has_offsets(struct fd *fd) {
    return fd->ops != &socket_fdops && fd->ops->lseek != NULL;
}

static ssize_t pipe_to_file(struct pipe *pipe, struct fd *out, size_t size, bool nonblock, off_t_ *off) {
    bool host_pipe = fd_is_host_pipe(out);
    size_t chunk = size < SPLICE_CHUNK ? size : SPLICE_CHUNK;
    // Ready to write means this much room, no more.
    if (host_pipe && nonblock && chunk > PIPE_BUF)
        chunk = PIPE_BUF;
    char *buf = malloc(chunk);
    if (buf == NULL)
        return _ENOMEM;
    size_t total = 0;
    ssize_t res = 0;
    while (total < size) {
        // Only the first bytes are waited for.
        res = pipe_take_begin(pipe, nonblock || total > 0, buf, size - total < chunk ? size - total : chunk);
        if (res <= 0)
            break;
        size_t have = res;
        if (host_pipe && nonblock && !(out->ops->poll(out) & (POLL_WRITE | POLL_ERR | POLL_HUP)))
            res = _EAGAIN;
        else
            res = rw_call(out, buf, have, true, off != NULL, off != NULL ? *off : 0);
        size_t took = res <= 0 ? 0 : (size_t) res < have ? (size_t) res : have;
        pipe_take_end(pipe, took);
        total += took;
        if (off != NULL)
            *off += took;
        if (took < have)
            break;
    }
    free(buf);
    if (total > 0 && off != NULL && fsnotify_active())
        fsnotify_fd_event(out, IN_MODIFY_);
    return total > 0 ? (ssize_t) total : res;
}

static ssize_t file_to_pipe(struct fd *in, struct pipe *pipe, size_t size, bool nonblock, off_t_ *off) {
    ssize_t room = pipe_give_begin(pipe, nonblock, size);
    if (room < 0)
        return room;
    char *buf = malloc(room);
    ssize_t res;
    if (buf == NULL)
        res = _ENOMEM;
    else if (fd_is_host_pipe(in) && nonblock && !(in->ops->poll(in) & (POLL_READ | POLL_ERR | POLL_HUP)))
        res = _EAGAIN;
    else
        res = rw_call(in, buf, room, false, off != NULL, off != NULL ? *off : 0);
    if (res > room)
        res = room;
    pipe_give_end(pipe, buf, res > 0 ? res : 0);
    free(buf);
    if (res > 0 && off != NULL) {
        *off += res;
        if (fsnotify_active())
            fsnotify_fd_event(in, IN_ACCESS_);
    }
    return res;
}

// A file into a host's pipe: read at a position that moves by what was
// written, so nothing has to be put back.
static ssize_t file_to_host_pipe(struct fd *in, struct fd *out, size_t size, bool nonblock, off_t_ *off) {
    off_t_ pos;
    if (off != NULL) {
        pos = *off;
    } else {
        lock(&in->lock);
        pos = in->ops->lseek(in, 0, LSEEK_CUR);
        unlock(&in->lock);
        if (pos < 0)
            return pos;
    }
    size_t chunk = nonblock ? PIPE_BUF : SPLICE_CHUNK;
    if (chunk > size)
        chunk = size;
    char *buf = malloc(chunk);
    if (buf == NULL)
        return _ENOMEM;
    if (nonblock && !(out->ops->poll(out) & (POLL_WRITE | POLL_ERR | POLL_HUP))) {
        free(buf);
        return _EAGAIN;
    }
    ssize_t res = rw_call(in, buf, chunk, false, true, pos);
    if (res > 0)
        res = rw_call(out, buf, res, true, false, 0);
    free(buf);
    if (res <= 0)
        return res;
    if (off != NULL) {
        *off = pos + res;
    } else {
        lock(&in->lock);
        in->ops->lseek(in, pos + res, LSEEK_SET);
        unlock(&in->lock);
    }
    return res;
}

static ssize_t do_splice(struct fd *in, off_t_ *in_off, struct fd *out, off_t_ *out_off,
        size_t size, bool nonblock) {
    struct pipe *in_pipe = fd_pipe(in), *out_pipe = fd_pipe(out);
    bool from_pipe = in_pipe != NULL || fd_is_host_pipe(in), to_pipe = out_pipe != NULL || fd_is_host_pipe(out);
    if (!may_read(in) || !may_write(out))
        return _EBADF;
    if (from_pipe && to_pipe) {
        if (in_pipe != NULL && in_pipe == out_pipe)
            return _EINVAL;
        if ((splice_flags(in) | splice_flags(out)) & O_NONBLOCK_)
            nonblock = true;
        if (in_pipe != NULL && out_pipe != NULL)
            return pipe_to_pipe(in_pipe, out_pipe, size, nonblock, false);
        if (in_pipe != NULL)
            return pipe_to_file(in_pipe, out, size, nonblock, NULL);
        if (out_pipe != NULL)
            return file_to_pipe(in, out_pipe, size, nonblock, NULL);
        return _EINVAL;
    }
    if (from_pipe) {
        if (out_off != NULL && !has_offsets(out))
            return _EINVAL;
        if (splice_flags(out) & O_APPEND_)
            return _EINVAL;
        if (out_off != NULL && *out_off < 0)
            return _EINVAL;
        // Nothing can be put back into a host's pipe, so nothing is taken
        // from one for a file or socket that may refuse it: programs then
        // read and write instead.
        if (in_pipe == NULL || !can_splice(out) || (out->ops->write == NULL && out->ops->pwrite == NULL))
            return _EINVAL;
        if (splice_flags(in) & O_NONBLOCK_)
            nonblock = true;
        return pipe_to_file(in_pipe, out, size, nonblock, out_off);
    }
    if (to_pipe) {
        if (in_off != NULL && !has_offsets(in))
            return _EINVAL;
        if (in_off != NULL && *in_off < 0)
            return _EINVAL;
        if (splice_flags(out) & O_NONBLOCK_)
            nonblock = true;
        if (!can_splice(in) || (in->ops->read == NULL && in->ops->pread == NULL)) {
            // As on Linux, a pipe that is full or has no reader comes first.
            ssize_t room = out_pipe != NULL ? pipe_give_begin(out_pipe, nonblock, 1) : _EINVAL;
            if (room < 0)
                return room;
            pipe_give_end(out_pipe, NULL, 0);
            return _EINVAL;
        }
        if (out_pipe != NULL) {
            ssize_t res = file_to_pipe(in, out_pipe, size, nonblock, in_off);
            // Linux's answer for a Unix socket without a peer.
            if (res == _ENOTCONN && in->ops == &socket_fdops && in->socket.domain == AF_LOCAL_)
                res = _EINVAL;
            return res;
        }
        // The same the other way round: only what can be read again.
        if (!S_ISREG(splice_type(in)) || in->ops->lseek == NULL)
            return _EINVAL;
        return file_to_host_pipe(in, out, size, nonblock, in_off);
    }
    return _EINVAL;
}

dword_t sys_splice(fd_t in_f, addr_t in_off_addr, fd_t out_f, addr_t out_off_addr, size_t size, dword_t flags) {
    STRACE("splice(%d, %#llx, %d, %#llx, %zu, %#x)", in_f, (unsigned long long) in_off_addr,
            out_f, (unsigned long long) out_off_addr, size, flags);
    if (size == 0)
        return 0;
    if (flags & ~SPLICE_F_ALL_)
        return _EINVAL;
    struct fd *in FD_REF = f_get_retained(in_f);
    if (in == NULL || (in->flags & O_PATH_))
        return _EBADF;
    struct fd *out FD_REF = f_get_retained(out_f);
    if (out == NULL || (out->flags & O_PATH_))
        return _EBADF;
    if ((in_off_addr != 0 && (fd_pipe(in) != NULL || fd_is_host_pipe(in))) ||
            (out_off_addr != 0 && (fd_pipe(out) != NULL || fd_is_host_pipe(out))))
        return _ESPIPE;
    off_t_ in_off, out_off;
    if (out_off_addr != 0 && user_get(out_off_addr, out_off))
        return _EFAULT;
    if (in_off_addr != 0 && user_get(in_off_addr, in_off))
        return _EFAULT;
    if (size > SPLICE_MAX_)
        size = SPLICE_MAX_;
    ssize_t res = do_splice(in, in_off_addr != 0 ? &in_off : NULL, out, out_off_addr != 0 ? &out_off : NULL,
            size, flags & SPLICE_F_NONBLOCK_);
    if (res < 0)
        return res;
    if (out_off_addr != 0 && user_put(out_off_addr, out_off))
        return _EFAULT;
    if (in_off_addr != 0 && user_put(in_off_addr, in_off))
        return _EFAULT;
    return res;
}

dword_t sys_tee(fd_t in_f, fd_t out_f, size_t size, dword_t flags) {
    STRACE("tee(%d, %d, %zu, %#x)", in_f, out_f, size, flags);
    if (flags & ~SPLICE_F_ALL_)
        return _EINVAL;
    if (size == 0)
        return 0;
    struct fd *in FD_REF = f_get_retained(in_f);
    if (in == NULL || (in->flags & O_PATH_))
        return _EBADF;
    struct fd *out FD_REF = f_get_retained(out_f);
    if (out == NULL || (out->flags & O_PATH_))
        return _EBADF;
    if (!may_read(in) || !may_write(out))
        return _EBADF;
    struct pipe *in_pipe = fd_pipe(in), *out_pipe = fd_pipe(out);
    if (in_pipe == NULL || out_pipe == NULL || in_pipe == out_pipe)
        return _EINVAL;
    bool nonblock = (flags & SPLICE_F_NONBLOCK_) || ((in->flags | out->flags) & O_NONBLOCK_);
    if (size > SPLICE_MAX_)
        size = SPLICE_MAX_;
    return pipe_to_pipe(in_pipe, out_pipe, size, nonblock, true);
}

// Copies up to size bytes between buf and the guest's vector from byte skip
// of it on, and returns how many: fewer at a page the guest cannot access.
static size_t vector_copy(struct iovec_ *iov, unsigned count, size_t skip, char *buf, size_t size, bool to_guest) {
    size_t done = 0;
    for (unsigned i = 0; i < count && done < size; i++) {
        if (skip >= iov[i].len) {
            skip -= iov[i].len;
            continue;
        }
        addr_t addr = iov[i].base + skip;
        size_t want = iov[i].len - skip;
        skip = 0;
        if (want > size - done)
            want = size - done;
        size_t ok = user_accessible(addr, want, to_guest);
        if (ok > 0 && (to_guest ? user_write(addr, buf + done, ok) : user_read(addr, buf + done, ok)))
            break;
        done += ok;
        if (ok < want)
            break;
    }
    return done;
}

static ssize_t vector_to_pipe(struct iovec_ *iov, unsigned count, size_t size, struct pipe *pipe, bool nonblock) {
    ssize_t room = pipe_give_begin(pipe, nonblock, size);
    if (room < 0)
        return room;
    char *buf = malloc(room);
    size_t got = buf != NULL ? vector_copy(iov, count, 0, buf, room, false) : 0;
    pipe_give_end(pipe, buf, got);
    ssize_t res = got > 0 ? (ssize_t) got : buf == NULL ? _ENOMEM : _EFAULT;
    free(buf);
    return res;
}

static ssize_t pipe_to_vector(struct pipe *pipe, struct iovec_ *iov, unsigned count, size_t size, bool nonblock) {
    size_t chunk = size < SPLICE_CHUNK ? size : SPLICE_CHUNK;
    char *buf = malloc(chunk);
    if (buf == NULL)
        return _ENOMEM;
    size_t total = 0;
    ssize_t res = 0;
    while (total < size) {
        res = pipe_take_begin(pipe, nonblock || total > 0, buf, size - total < chunk ? size - total : chunk);
        if (res <= 0)
            break;
        size_t put = vector_copy(iov, count, total, buf, res, true);
        pipe_take_end(pipe, put);
        total += put;
        if (put < (size_t) res) {
            res = _EFAULT;
            break;
        }
    }
    free(buf);
    return total > 0 ? (ssize_t) total : res;
}

// Into a host's pipe without waiting: as long as there is room, and no more at
// a time than ready to write means.
static ssize_t vector_to_host_pipe(struct iovec_ *iov, unsigned count, size_t size, struct fd *fd) {
    char buf[PIPE_BUF];
    size_t total = 0;
    ssize_t res = 0;
    while (total < size) {
        if (!(fd->ops->poll(fd) & (POLL_WRITE | POLL_ERR | POLL_HUP))) {
            res = _EAGAIN;
            break;
        }
        size_t got = vector_copy(iov, count, total, buf, size - total < sizeof(buf) ? size - total : sizeof(buf), false);
        if (got == 0) {
            res = _EFAULT;
            break;
        }
        res = rw_call(fd, buf, got, true, false, 0);
        if (res <= 0)
            break;
        total += res;
        if ((size_t) res < got)
            break;
    }
    return total > 0 ? (ssize_t) total : res;
}

dword_t sys_vmsplice(fd_t f, addr_t iov_addr, size_t count, dword_t flags) {
    STRACE("vmsplice(%d, %#llx, %zu, %#x)", f, (unsigned long long) iov_addr, count, flags);
    if (flags & ~SPLICE_F_ALL_)
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL || (fd->flags & O_PATH_))
        return _EBADF;
    if (count > UINT32_MAX)
        return _EINVAL;
    struct iovec_ *iov = read_iovec(iov_addr, (unsigned) count);
    if (IS_ERR(iov))
        return PTR_ERR(iov);
    size_t size = 0;
    for (size_t i = 0; i < count; i++)
        size += iov[i].len;
    if (size > SPLICE_MAX_)
        size = SPLICE_MAX_;
    // Unlike the others it goes by its own flag only, not by O_NONBLOCK.
    bool nonblock = flags & SPLICE_F_NONBLOCK_, write = may_write(fd);
    struct pipe *pipe = fd_pipe(fd);
    ssize_t res;
    if (size == 0) {
        res = 0;
    } else if (pipe != NULL) {
        res = write ? vector_to_pipe(iov, count, size, pipe, nonblock) :
            pipe_to_vector(pipe, iov, count, size, nonblock);
    } else if (!fd_is_host_pipe(fd)) {
        res = _EBADF;
    } else if (nonblock && write) {
        res = vector_to_host_pipe(iov, count, size, fd);
    } else if (nonblock && !(fd->ops->poll(fd) & (POLL_READ | POLL_ERR | POLL_HUP))) {
        res = _EAGAIN;
    } else {
        res = (int_t) (write ? sys_writev(f, iov_addr, count) : sys_readv(f, iov_addr, count));
    }
    free(iov);
    return res;
}
