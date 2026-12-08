//
//  GuestRegularFile.h
//
//  Reading and writing a regular guest file from the app's own code. A FIFO
//  at the path must never make open() wait (the host's open of a FIFO blocks
//  until the other end is opened, beyond any cancel), so every open is
//  non-blocking, and anything that turns out not to be a regular file is
//  refused. A device or a directory is not opened at all when the path
//  already names one; the one exception is the null device as the output
//  of a command (GUEST_FILE_FOLLOW), known by its device number, not by its
//  name. Plain C, header only, so a host test can run it against the guest
//  file layer (tests/overlay).
//

#ifndef GUEST_REGULAR_FILE_H
#define GUEST_REGULAR_FILE_H

#include <stdbool.h>
#include <sys/stat.h>
#include "misc.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/devices.h"

enum guest_file_rule {
    // A link at the path is refused (ELOOP), as is anything else that is
    // not a regular file (EINVAL, EISDIR for a directory).
    GUEST_FILE_NO_LINK,
    // The app's own files: anything at the path that is not a regular file
    // or a directory is removed first and the file made new.
    GUEST_FILE_REPLACE,
    // A path a program named: links are followed, as the program's own
    // open would follow them; what they lead to must be a regular file or
    // the null device (`-o /dev/null`).
    GUEST_FILE_FOLLOW,
};

// 0 when path names a regular file, _ENOENT when nothing is there,
// _EISDIR for a directory, _EINVAL for anything else (a link too, unless
// follow), or another error of the file layer.
static inline int guest_regular_check(const char *path, bool follow) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, follow);
    if (err < 0)
        return err;
    if ((stat.mode & S_IFMT) == S_IFDIR)
        return _EISDIR;
    return (stat.mode & S_IFMT) == S_IFREG ? 0 : _EINVAL;
}

// Whether stat describes the null device: a character device with the
// null device's number, whatever its name.
static inline bool guest_is_null_device(const struct statbuf *stat) {
    return (stat->mode & S_IFMT) == S_IFCHR && stat->rdev == dev_make(MEM_MAJOR, DEV_NULL_MINOR);
}

// The null device at path (links followed): 0, or an error of the file layer.
static inline int guest_null_device_check(const char *path) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, true);
    if (err < 0)
        return err;
    return guest_is_null_device(&stat) ? 0 : _EINVAL;
}

// Closes fd and returns an error unless it is the null device.
static inline struct fd *guest_null_device_only(struct fd *fd) {
    if (IS_ERR(fd))
        return fd;
    struct statbuf stat;
    if (fd->type != S_IFCHR || fd->mount == NULL || fd->mount->fs->fstat(fd, &stat) < 0 ||
            !guest_is_null_device(&stat)) {
        fd_close(fd);
        return ERR_PTR(_EINVAL);
    }
    return fd;
}

// Closes fd and returns an error unless it is a regular file.
static inline struct fd *guest_regular_only(struct fd *fd) {
    if (IS_ERR(fd))
        return fd;
    if (fd->type != S_IFREG) {
        int err = fd->type == S_IFDIR ? _EISDIR : _EINVAL;
        fd_close(fd);
        return ERR_PTR(err);
    }
    return fd;
}

// Opens the regular file at path for reading.
static inline struct fd *guest_regular_open_read(const char *path, bool follow) {
    int err = guest_regular_check(path, follow);
    if (err < 0)
        return ERR_PTR(err);
    return guest_regular_only(generic_open(path, O_RDONLY_ | O_NONBLOCK_ | (follow ? 0 : O_NOFOLLOW_), 0));
}

// Opens the file at path for writing, emptied, or creates it with mode.
static inline struct fd *guest_regular_open_write(const char *path, int mode, enum guest_file_rule rule) {
    bool follow = rule == GUEST_FILE_FOLLOW;
    int err = guest_regular_check(path, follow);
    // Output thrown away: opened as it is, neither created nor emptied.
    if (err == _EINVAL && follow && guest_null_device_check(path) == 0)
        return guest_null_device_only(generic_open(path, O_WRONLY_ | O_NONBLOCK_, 0));
    if (err == _EINVAL && rule == GUEST_FILE_REPLACE) {
        err = generic_unlinkat(AT_PWD, path);
        if (err == 0)
            err = _ENOENT;
    }
    if (err < 0 && err != _ENOENT)
        return ERR_PTR(err);
    // Made new where nothing was, so nothing that appeared since is
    // written through; a link that leads nowhere is created through, as a
    // program's open(O_CREAT) would.
    int flags = O_WRONLY_ | O_CREAT_ | O_TRUNC_ | O_NONBLOCK_;
    if (!follow)
        flags |= O_NOFOLLOW_ | (err == _ENOENT ? O_EXCL_ : 0);
    return guest_regular_only(generic_open(path, flags, mode));
}

// Writes all of size bytes to fd: the bytes written, or the error.
static inline ssize_t guest_regular_write_all(struct fd *fd, const void *bytes, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = fd->ops->write != NULL ? fd->ops->write(fd, (const char *) bytes + done, size - done) : _EIO;
        if (n <= 0)
            return n < 0 ? n : _EIO;
        done += (size_t) n;
    }
    return (ssize_t) done;
}

// Reads the regular file at path, never through a link, into buf: the
// number of bytes read, _ENAMETOOLONG when the file fills buf (it may hold
// more), or the error.
static inline ssize_t guest_regular_read(const char *path, char *buf, size_t size) {
    struct fd *fd = guest_regular_open_read(path, false);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    size_t used = 0;
    ssize_t n = fd->ops->read != NULL ? 0 : _EINVAL;
    while (n == 0 && used < size && (n = fd->ops->read(fd, buf + used, size - used)) > 0) {
        used += (size_t) n;
        n = 0;
    }
    fd_close(fd);
    if (n < 0)
        return n;
    return used == size ? _ENAMETOOLONG : (ssize_t) used;
}

// Replaces the content of the file at path with size bytes, by rule: the
// number of bytes written, or the error.
static inline ssize_t guest_regular_write(const char *path, const void *bytes, size_t size, int mode,
        enum guest_file_rule rule) {
    struct fd *fd = guest_regular_open_write(path, mode, rule);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = guest_regular_write_all(fd, bytes, size);
    fd_close(fd);
    return n;
}

#endif
