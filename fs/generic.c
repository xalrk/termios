#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/dev.h"
#include "kernel/task.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fsnotify.h"

// Root, or the app's own code running with no guest task.
static bool fs_privileged(void) {
    return current == NULL || fs_superuser();
}

// A set-user-ID or set-group-ID program loses those bits when someone other
// than root may change its contents, as on Linux.
static bool mode_has_priv(mode_t_ mode) {
    return S_ISREG(mode) && ((mode & S_ISUID) || (mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP));
}

// Goes up when any file gets one of those bits, so that a write need not look
// at its file's mode unless that happened since the descriptor's last look.
static _Atomic uint64_t priv_changes = 1;

void fs_priv_changed(struct attr *attr) {
    if (attr->type == attr_mode && (attr->mode & (S_ISUID | S_ISGID)))
        atomic_fetch_add(&priv_changes, 1);
}

void fd_priv_written(struct fd *fd) {
    if (atomic_load(&fd->priv_checked) != atomic_load(&priv_changes) && !fs_privileged())
        fd_priv_drop(fd);
}

void fd_priv_drop(struct fd *fd) {
    uint64_t changes = atomic_load(&priv_changes);
    if (atomic_load(&fd->priv_checked) == changes)
        return;
    struct mount *mount = fd->mount;
    if ((fd->type != 0 && !S_ISREG(fd->type)) || (fd->flags & O_PATH_) || !(fd->flags & (O_WRONLY_ | O_RDWR_)) ||
            mount == NULL || mount->fs->fstat == NULL || mount->fs->fsetattr == NULL)
        return;
    struct statbuf stat;
    if (mount->fs->fstat(fd, &stat) < 0)
        return;
    if (mode_has_priv(stat.mode) &&
            mount->fs->fsetattr(fd, make_kill_priv_attr()) < 0)
        return;
    atomic_store(&fd->priv_checked, changes);
}

// The mount a path is on (at) and the one that serves it (mount), with the
// path made relative to it, ready to be changed: EROFS on a read-only mount.
// The path is made relative either way.
struct change {
    struct mount *mount, *at;
};

static int change_begin(struct change *change, char *path) {
    change->mount = mount_lookup(path, &change->at);
    int err = mount_write_begin(change->at);
    if (err < 0) {
        mount_release(change->at);
        mount_release(change->mount);
    }
    return err;
}

static void change_end(struct change *change) {
    mount_write_end(change->at);
    mount_release(change->at);
    mount_release(change->mount);
}

// Whether open descriptors are counted in the inode, so that a program is not
// started while it is written: where an inode number names one file for as
// long as it is open, whatever happens to its name.
static bool counts_writers(struct mount *mount) {
    return mount->fs == &fakefs || mount->fs == &tmpfs;
}

static int inode_write_begin(struct inode_data *inode) {
    lock(&inodes_lock);
    int err = inode->executing != 0 ? _ETXTBSY : 0;
    if (err == 0)
        inode->writers++;
    unlock(&inodes_lock);
    return err;
}

static void inode_write_end(struct inode_data *inode) {
    lock(&inodes_lock);
    inode->writers--;
    unlock(&inodes_lock);
}

int fd_exec_begin(struct fd *fd) {
    if (fd->inode == NULL)
        return 0;
    lock(&inodes_lock);
    int err = fd->inode->writers != 0 ? _ETXTBSY : 0;
    if (err == 0)
        fd->inode->executing++;
    unlock(&inodes_lock);
    return err;
}

void fd_exec_end(struct fd *fd) {
    if (fd->inode != NULL)
        inode_executing_add(fd->inode, -1);
}

int fd_write_hold(struct fd *fd) {
    if (fd->writes || fd->mount == NULL)
        return 0;
    int err = mount_write_begin(fd_mount(fd));
    fd->writes = err == 0;
    return err;
}

int fd_write_hold_file(struct fd *fd) {
    int err = fd_write_hold(fd);
    if (err == 0 && !fd->writes_inode) {
        err = inode_write_begin(fd->inode);
        fd->writes_inode = err == 0;
    }
    return err;
}

int fd_hold_file(struct fd *fd, int flags) {
    bool writes = flags & (O_WRONLY_ | O_RDWR_);
    if (writes) {
        int err = fd_write_hold_file(fd);
        if (err < 0)
            return err;
    } else if (!fd->reads_inode) {
        atomic_fetch_add(&fd->inode->readers, 1);
        fd->reads_inode = true;
    }
    return inode_lease_break(fd->inode, writes || (flags & O_TRUNC_), !(flags & O_NONBLOCK_));
}

void fd_mount_put(struct fd *fd) {
    if (fd->reads_inode)
        atomic_fetch_sub(&fd->inode->readers, 1);
    if (fd->writes_inode)
        inode_write_end(fd->inode);
    if (fd->writes)
        mount_write_end(fd_mount(fd));
    if (fd->bind != NULL)
        mount_release(fd->bind);
    fd->writes = fd->writes_inode = fd->reads_inode = false;
    fd->bind = NULL;
}

// Gives a new descriptor the mounts found by mount_lookup, references and all.
static void fd_set_mount(struct fd *fd, struct mount *mount, struct mount *at) {
    fd->mount = mount;
    if (at != mount)
        fd->bind = at;
    else
        mount_release(at);
}

static bool ends_with_slash(const char *path) {
    size_t n = strlen(path);
    return n > 0 && path[n - 1] == '/';
}

// how: openat2's limits on the walk, or NULL.
// The truncation of O_TRUNC, once the open file has passed its checks. A
// descriptor for reading cannot do it: the file is opened again for writing,
// and only if its name still leads to the same one.
static int truncate_opened(struct mount *mount, const char *path, struct fd *fd, const struct statbuf *stat) {
    if (mount->fs->fsetattr == NULL)
        return 0;
    if (fd->flags & (O_WRONLY_ | O_RDWR_))
        return mount->fs->fsetattr(fd, make_attr(size, 0));
    // Counted as being written meanwhile, so that no program starts from it.
    bool counts = counts_writers(mount);
    int err = counts ? inode_write_begin(fd->inode) : inode_is_executing(mount, stat->inode) ? _ETXTBSY : 0;
    if (err < 0)
        return err;
    struct fd *writer = mount->fs->open(mount, path, O_WRONLY_, 0);
    if (IS_ERR(writer)) {
        if (counts)
            inode_write_end(fd->inode);
        return PTR_ERR(writer);
    }
    mount_retain(mount);
    writer->mount = mount;
    struct statbuf found;
    err = mount->fs->fstat(writer, &found);
    if (err >= 0)
        err = found.inode == stat->inode && S_ISREG(found.mode) ? mount->fs->fsetattr(writer, make_attr(size, 0)) : _ENOENT;
    fd_close(writer);
    if (counts)
        inode_write_end(fd->inode);
    return err;
}

// O_TMPFILE: a file without a name on the file system of the directory path.
static struct fd *open_nameless(char *path, int flags, int mode) {
    if (!(flags & O_DIRECTORY_) || !(flags & (O_WRONLY_ | O_RDWR_)))
        return ERR_PTR(_EINVAL);
    struct mount *at_mount, *mount = mount_lookup(path, &at_mount);
    struct statbuf dir;
    int err = mount->fs->stat != NULL ? mount->fs->stat(mount, path, &dir) : _EOPNOTSUPP;
    if (err == 0 && !S_ISDIR(dir.mode))
        err = _ENOTDIR;
    bool held = err == 0 && (err = mount_write_begin(at_mount)) == 0;
    if (err == 0)
        err = access_check(&dir, AC_W | AC_X);
    if (err == 0 && mount->fs->open_nameless == NULL)
        err = _EOPNOTSUPP;
    struct fd *fd = err < 0 ? ERR_PTR(err) : mount->fs->open_nameless(mount, path, flags, mode);
    if (IS_ERR(fd)) {
        if (held)
            mount_write_end(at_mount);
        mount_release(at_mount);
        mount_release(mount);
        return fd;
    }
    fd_set_mount(fd, mount, at_mount);
    struct statbuf stat;
    err = mount->fs->fstat(fd, &stat);
    if (err == 0 && (fd->inode = inode_get(mount, stat.inode)) == NULL)
        err = _ENOMEM;
    fd->type = S_IFREG;
    fd->flags = flags & ~(O_TMPFILE_BIT_ | O_DIRECTORY_);
    if (err == 0)
        err = fd_hold_file(fd, flags);
    mount_write_end(fd_mount(fd));
    if (err < 0) {
        fd_close(fd);
        return ERR_PTR(err);
    }
    return fd;
}

// How often an open looks again when a file it found missing is there after
// all. More than a few times means a file that stat does not see.
#define CREATE_TRIES 100

static struct fd *generic_openat_impl(struct fs_info *fs, struct fd *at,
        const char *path_raw, int flags, int mode, const struct open_walk *how) {
    if (flags & O_RDWR_ && flags & O_WRONLY_)
        return ERR_PTR(_EINVAL);
    if (!(flags & O_PATH_) && (flags & O_CREAT_)) {
        if (flags & O_DIRECTORY_)
            return ERR_PTR(_EINVAL);
        if (ends_with_slash(path_raw))
            return ERR_PTR(_EISDIR);
    }

    // Linux ignores every other flag with O_PATH: no create, no truncation,
    // and the host file is opened for reading only.
    if (flags & O_PATH_)
        flags &= O_PATH_ | O_CLOEXEC_ | O_DIRECTORY_ | O_NOFOLLOW_;

    // TODO really, really, seriously reconsider what I'm doing with the strings
    char path[MAX_PATH];
    // O_NOFOLLOW has to be honored here rather than by handing the flag to the
    // host open(): path_normalize resolves the final component itself, so by
    // the time the fs open() runs the symlink is already gone. Leaving it
    // unresolved makes the S_ISLNK check below return ELOOP, as Linux does.
    // O_CREAT with O_EXCL never follows a final symbolic link either: the
    // link exists, so the open fails with EEXIST (lock files: git's
    // index.lock, a dangling link left by another program).
    bool exclusive = (flags & O_CREAT_) && (flags & O_EXCL_);
    if ((flags & O_TMPFILE_BIT_) && (flags & O_CREAT_))
        return ERR_PTR(_EINVAL);
    int normalize_flags = (flags & O_NOFOLLOW_ || exclusive ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW) |
        (flags & O_CREAT_ ? N_PARENT_DIR_WRITE : 0);
    int err = fs ? path_normalize_in_fs(fs, at, path_raw, path, normalize_flags) :
        how ? path_normalize_how(at, path_raw, path, normalize_flags | how->flags, how->in_root) :
        path_normalize(at, path_raw, path, normalize_flags);
    if (err < 0)
        return ERR_PTR(err);
    if (flags & O_TMPFILE_BIT_)
        return open_nameless(path, flags, mode);
    bool path_only = flags & O_PATH_;
    bool for_writing = (flags & (O_WRONLY_ | O_RDWR_)) && !path_only;
    bool truncates = (flags & O_TRUNC_) && !path_only;
    struct mount *at_mount, *mount = mount_lookup(path, &at_mount);
    // What opening may change is checked before the open that changes it.
    //
    // A file this open creates is opened with the access asked for, whatever
    // its mode, as on Linux (open(O_CREAT | O_WRONLY, 0444) succeeds). That
    // it was missing a moment ago is not enough: another program, root's
    // too, may make it in between, and its file is not this one's to open
    // unchecked. So the file system is asked to make a new file or fail.
    // The file checked here may be replaced before the open as well, so it
    // is truncated once it is open and checked again.
    bool creates = false; // makes the file
    bool held = false; // the mount stays writable until the open is done
    bool checked = ((flags & O_CREAT_) || truncates) && mount->fs->stat != NULL;
    int open_flags = checked ? flags & ~O_TRUNC_ : flags;
    int tries = 0;
look_again:
    if (checked) {
        struct statbuf existing;
        err = mount->fs->stat(mount, path, &existing);
        bool exists = err == 0;
        if (exists && exclusive) {
            err = _EEXIST;
            goto error_no_fd;
        }
        if (exists && S_ISDIR(existing.mode) && (flags & O_CREAT_)) {
            err = _EISDIR;
            goto error_no_fd;
        }
        if (!held)
            held = mount_write_begin(at_mount) == 0;
        if (!held) {
            // Devices, FIFOs and sockets open as they would without the
            // flags; a file is neither made nor truncated.
            if (exists)
                err = S_ISDIR(existing.mode) ? _EISDIR : S_ISREG(existing.mode) && truncates ? _EROFS : 0;
            else if (err == _ENOENT && (flags & O_CREAT_))
                err = _EROFS;
            if (err < 0)
                goto error_no_fd;
            open_flags &= ~(O_CREAT_ | O_EXCL_);
        }
        if (exists && truncates && S_ISREG(existing.mode)) {
            // O_TRUNC needs write permission whatever the access mode.
            err = access_check(&existing, AC_W);
            // A running program's file is not truncated (ETXTBSY).
            if (err == 0 && inode_is_executing(mount, existing.inode))
                err = _ETXTBSY;
            if (err < 0)
                goto error_no_fd;
        }
        creates = !exists && held && (flags & O_CREAT_) && tries < CREATE_TRIES;
    }
    struct fsnotify_obj before;
    bool notify = fsnotify_active() && (flags & (O_CREAT_ | O_TRUNC_));
    if (notify)
        fsnotify_lookup(mount, path, &before);
    uint64_t changes = atomic_load(&priv_changes);
    struct fd *fd = mount->fs->open(mount, path, creates ? open_flags | O_EXCL_ : open_flags, mode);
    if (IS_ERR(fd) && PTR_ERR(fd) == _EEXIST && creates && !exclusive) {
        tries++;
        sched_yield();
        goto look_again;
    }
    if (IS_ERR(fd)) {
        // if an error happens after this point, fd_close will release the
        // mounts, but right now we need to do it manually
        err = PTR_ERR(fd);
        goto error_no_fd;
    }
    fd_set_mount(fd, mount, at_mount);

    struct statbuf stat;
    // Filesystem callbacks must not run under the global inode lock. Procfs
    // fstat takes pids_lock; a proc reader can hold that while waiting on mm,
    // whose unmap path holds mm while calling inode_release: a lock cycle.
    // Fakefs already pins its inode during open, before metadata can vanish.
    // Other filesystems retain their opened object through fd itself.
    err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        goto error;
    if (fd->inode == NULL) {
        fd->inode = inode_get(mount, stat.inode);
        if (fd->inode == NULL) {
            err = _ENOMEM;
            goto error;
        }
    }
    fd->type = stat.mode & S_IFMT;
    fd->flags = flags;

    int accmode;
    if (flags & O_RDWR_) accmode = AC_R | AC_W;
    else if (flags & O_WRONLY_) accmode = AC_W;
    else accmode = AC_R;
    if (truncates && S_ISREG(stat.mode))
        accmode |= AC_W;
    // O_PATH names a file without opening it: no permission is needed, and
    // a link (left unresolved by O_NOFOLLOW), a device or a socket is the
    // object itself.
    if (for_writing && S_ISREG(stat.mode) && mount->sb_readonly) {
        err = _EROFS;
        goto error;
    }
    // A file this open creates is opened with the access asked for, whatever
    // its mode, as on Linux (open(O_CREAT | O_WRONLY, 0444) succeeds).
    if (!path_only && !creates) {
        err = access_check(&stat, accmode);
        if (err < 0)
            goto error;
    }

    // Reading without a trace in the access time is for the owner.
    if ((flags & O_NOATIME_) && !path_only && !fs_privileged() && current->fsuid != stat.uid) {
        err = _EPERM;
        goto error;
    }

    if (S_ISLNK(fd->type) && !path_only) {
        // path_normalize should have resolved symlinks, but if it didn't,
        // return an error instead of crashing the whole app.
        err = _ELOOP;
        goto error;
    }
    if ((S_ISBLK(fd->type) || S_ISCHR(fd->type)) && !path_only) {
        int type;
        if (S_ISBLK(fd->type))
            type = DEV_BLOCK;
        else
            type = DEV_CHAR;
        // Device nodes on a nodev mount do not open, as on Linux.
        err = _EACCES;
        if (fd_mount(fd)->flags & MS_NODEV_)
            goto error;
        err = dev_open(dev_major(stat.rdev), dev_minor(stat.rdev), type, fd);
        if (err < 0)
            goto error;
    }
    err = _ENXIO;
    if (S_ISSOCK(fd->type) && !path_only)
        goto error;
    err = _EISDIR;
    if (S_ISDIR(fd->type) && flags & (O_RDWR_ | O_WRONLY_))
        goto error;
    err = _ENOTDIR;
    if (!S_ISDIR(fd->type) && flags & O_DIRECTORY_)
        goto error;
    if (S_ISREG(fd->type) && !path_only) {
        err = 0;
        if (counts_writers(mount))
            err = fd_hold_file(fd, flags);
        else if (for_writing)
            err = fd_write_hold(fd);
        if (err == 0 && for_writing && !counts_writers(mount) && inode_is_executing(mount, stat.inode))
            err = _ETXTBSY;
        if (err < 0)
            goto error;
    }
    // Opened for writing by someone other than root: a set-user-ID or
    // set-group-ID program loses those bits now, before any write, mapping
    // or copy into it (Linux clears them at the first write).
    if (for_writing && !creates && !fs_privileged() && mode_has_priv(stat.mode) &&
            mount->fs->fsetattr != NULL) {
        err = mount->fs->fsetattr(fd, make_kill_priv_attr());
        if (err < 0)
            goto error;
        stat.mode = setattr_chown_mode(stat.mode);
    }
    if (for_writing && !mode_has_priv(stat.mode))
        atomic_store(&fd->priv_checked, changes);
    if (checked && truncates && !creates && S_ISREG(fd->type)) {
        err = held ? truncate_opened(mount, path, fd, &stat) : _EROFS;
        if (err < 0)
            goto error;
    }
    if (notify && before.mount != NULL) {
        fsnotify_opened(&before, fd); // IN_CREATE for a new file
        if (before.has_ino && flags & O_TRUNC_ && flags & (O_WRONLY_ | O_RDWR_) && S_ISREG(fd->type))
            fd->fsnotify_flags |= FSNOTIFY_FD_TRUNCATED; // reported after IN_OPEN
    }
    err = 0;

error:
    if (held)
        mount_write_end(fd_mount(fd));
    if (err == 0)
        return fd;
    fd_close(fd);
    return ERR_PTR(err);

error_no_fd:
    if (held)
        mount_write_end(at_mount);
    mount_release(at_mount);
    mount_release(mount);
    return ERR_PTR(err);
}

struct fd *generic_openat(struct fd *at, const char *path, int flags, int mode) {
    return generic_openat_impl(NULL, at, path, flags, mode, NULL);
}

struct fd *generic_openat_how(struct fd *at, const char *path, int flags, int mode, const struct open_walk *how) {
    return generic_openat_impl(NULL, at, path, flags, mode, how);
}

struct fd *generic_open_in_fs(struct fs_info *fs, const char *path, int flags, int mode) {
    return generic_openat_impl(fs, AT_PWD, path, flags, mode, NULL);
}

struct fd *generic_open(const char *path, int flags, int mode) {
    return generic_openat(AT_PWD, path, flags, mode);
}

// The rest of generic_openat for a program: path is relative to mount.
static struct fd *open_exec(struct mount *mount, struct mount *at_mount, const char *path) {
    struct statbuf stat;
    int err = mount->fs->stat != NULL ? mount->fs->stat(mount, path, &stat) : _EACCES;
    // Looked at before the open too: opening a FIFO or a device would wait or
    // have an effect.
    if (err == 0)
        err = S_ISLNK(stat.mode) ? _ELOOP : !S_ISREG(stat.mode) ? _EACCES : access_check(&stat, AC_X);
    struct fd *fd = err < 0 ? ERR_PTR(err) : mount->fs->open(mount, path, O_RDONLY_, 0);
    if (IS_ERR(fd)) {
        mount_release(at_mount);
        mount_release(mount);
        return fd;
    }
    fd_set_mount(fd, mount, at_mount);
    err = mount->fs->fstat(fd, &stat);
    if (err == 0 && !S_ISREG(stat.mode))
        err = _EACCES;
    if (err == 0)
        err = access_check(&stat, AC_X);
    if (err == 0 && fd->inode == NULL) {
        fd->inode = inode_get(mount, stat.inode);
        if (fd->inode == NULL)
            err = _ENOMEM;
    }
    if (err == 0 && counts_writers(mount))
        err = fd_hold_file(fd, O_RDONLY_);
    if (err < 0) {
        fd_close(fd);
        return ERR_PTR(err);
    }
    fd->type = S_IFREG;
    fd->flags = O_RDONLY_;
    return fd;
}

struct fd *generic_open_exec(struct fd *at, const char *path_raw, int flags) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, flags & O_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return ERR_PTR(err);
    struct mount *at_mount, *mount = mount_lookup(path, &at_mount);
    return open_exec(mount, at_mount, path);
}

struct fd *generic_open_exec_fd(struct fd *named) {
    struct mount *mount = named->mount;
    if (S_ISLNK(named->type))
        return ERR_PTR(_ELOOP);
    if (!S_ISREG(named->type) || is_adhoc_fd(named))
        return ERR_PTR(_EACCES);
    // These hold the file itself open for reading, also with O_PATH and once
    // its name is gone.
    if (mount->fs == &fakefs || mount->fs == &tmpfs)
        return fd_retain(named);
    char path[MAX_PATH];
    int err = mount->fs->getpath != NULL ? mount->fs->getpath(named, path) : _EACCES;
    if (err < 0)
        return ERR_PTR(err);
    mount_retain(mount);
    mount_retain(fd_mount(named));
    struct fd *fd = open_exec(mount, fd_mount(named), path);
    if (!IS_ERR(fd) && (named->inode == NULL || fd->inode->number != named->inode->number)) {
        fd_close(fd); // another file has the name now
        return ERR_PTR(_ENOENT);
    }
    return fd;
}

// The full path of buf, a path in the file system of mount, seen through it.
static int mount_full_path(struct mount *mount, char *buf) {
    int err = 0;
    // Paths are resolved as strings. A lazily unmounted mount no longer has
    // a path: one built from its old mount point would name whatever is
    // there now, so a working directory or directory descriptor left inside
    // it resolves nothing (Linux would resolve inside the detached tree).
    // What a bind mount does not show has no path through it either.
    lock(&mounts_lock);
    const char *point = mount->point, *root = mount->root != NULL ? mount->root : "";
    size_t root_len = strlen(root), point_len = strlen(point), len = strlen(buf);
    if (mount->detached || strncmp(buf, root, root_len) != 0 ||
            (root_len != 0 && buf[root_len] != '/' && buf[root_len] != '\0' &&
             strcmp(buf + root_len, " (deleted)") != 0)) {
        err = _ENOENT;
    } else if (len - root_len + point_len >= MAX_PATH) {
        err = _ENAMETOOLONG;
    } else {
        memmove(buf + point_len, buf + root_len, len - root_len + 1);
        memcpy(buf, point, point_len);
    }
    unlock(&mounts_lock);
    if (err < 0)
        return err;
    if (buf[0] == '\0')
        strcpy(buf, "/");
    return 0;
}

int generic_getpath(struct fd *fd, char *buf) {
    int err = fd->mount->fs->getpath(fd, buf);
    return err < 0 ? err : mount_full_path(fd_mount(fd), buf);
}

int fd_handle_key(struct fd *fd, uint64_t *key) {
    struct mount *mount = fd->mount;
    if (mount == NULL || fd->inode == NULL || mount->fs->handle_key == NULL)
        return _EOPNOTSUPP;
    return mount->fs->handle_key(fd, key);
}

// Whether fd is open on the file of a handle, on the mount it is opened from.
static bool is_handle_file(struct fd *fd, struct mount *mount, ino_t inode, uint64_t key) {
    uint64_t found;
    return fd->mount == mount && fd->inode != NULL && fd->inode->number == inode &&
        fd_handle_key(fd, &found) == 0 && found == key;
}

struct fd *generic_open_handle(struct fd *in, ino_t inode, uint64_t key, int flags) {
    struct mount *mount = in->mount;
    if (mount == NULL || mount->fs->handle_path == NULL)
        return ERR_PTR(_ESTALE);
    bool truncates = (flags & O_TRUNC_) && !(flags & O_PATH_) && (flags & (O_WRONLY_ | O_RDWR_));
    int open_flags = (flags & ~(O_CREAT_ | O_EXCL_ | O_TRUNC_ | O_TMPFILE_BIT_)) | O_NOFOLLOW_;
    // By a path the file has, as far as this process can see one. Another
    // file may have it by the time it is opened: looked at before anything is
    // opened, which may wait or have an effect, and again after.
    for (int tries = 0; tries < 20; tries++) {
        char path[MAX_PATH + 1], root[MAX_PATH];
        if (mount->fs->handle_path(mount, inode, path) < 0 || mount_full_path(fd_mount(in), path) < 0)
            return ERR_PTR(_ESTALE);
        if (current_root_path(root) < 0 || (root[0] != '\0' && !path_strip_root(path, root)))
            return ERR_PTR(_ESTALE);
        struct fd *fd = generic_open(path, O_PATH_ | O_NOFOLLOW_, 0);
        if (IS_ERR(fd))
            continue;
        bool found = is_handle_file(fd, mount, inode, key);
        // The file that has the inode number now is another one.
        bool other = !found && fd->mount == mount && fd->inode != NULL && fd->inode->number == inode;
        fd_close(fd);
        if (other)
            return ERR_PTR(_ESTALE);
        if (!found)
            continue;
        fd = generic_open(path, open_flags, 0);
        if (IS_ERR(fd))
            return fd;
        if (!is_handle_file(fd, mount, inode, key)) {
            fd_close(fd);
            continue;
        }
        if (truncates && S_ISREG(fd->type)) {
            int err = mount->fs->fsetattr != NULL ? mount->fs->fsetattr(fd, make_attr(size, 0)) : 0;
            if (err < 0) {
                fd_close(fd);
                return ERR_PTR(err);
            }
        }
        if (!(flags & O_NOFOLLOW_))
            fd->flags &= ~O_NOFOLLOW_;
        return fd;
    }
    return ERR_PTR(_ESTALE);
}

int current_root_path(char *out) {
    out[0] = '\0';
    if (current == NULL || current->fs == NULL)
        return 0;
    lock(&current->fs->lock);
    struct fd *root = current->fs->root != NULL ? fd_retain(current->fs->root) : NULL;
    unlock(&current->fs->lock);
    if (root == NULL)
        return 0;
    int err = generic_getpath(root, out);
    fd_close(root);
    if (err < 0) {
        out[0] = '\0';
        return err;
    }
    if (strcmp(out, "/") == 0)
        out[0] = '\0';
    return 0;
}

bool path_strip_root(char *path, const char *root) {
    size_t n = strlen(root);
    if (path[0] != '/')
        return false;
    if (n == 0)
        return true;
    if (strncmp(path, root, n) != 0 || (path[n] != '\0' && path[n] != '/'))
        return false;
    if (path[n] == '\0')
        strcpy(path, "/");
    else
        memmove(path, path + n, strlen(path + n) + 1);
    return true;
}

int generic_getpath_seen(struct fd *fd, char *buf, bool *outside) {
    if (outside != NULL)
        *outside = false;
    int err = generic_getpath(fd, buf);
    if (err < 0 || buf[0] != '/')
        return err;
    char root[MAX_PATH];
    if (current_root_path(root) < 0 || root[0] == '\0')
        return 0;
    if (!path_strip_root(buf, root) && outside != NULL)
        *outside = true;
    return 0;
}

// Whether something is at a normalized path.
static bool path_exists(const char *path) {
    char trimmed[MAX_PATH];
    strcpy(trimmed, path);
    struct mount *mount = find_mount_and_trim_path(trimmed);
    struct statbuf stat;
    bool exists = mount->fs->stat != NULL && mount->fs->stat(mount, trimmed, &stat) >= 0;
    mount_release(mount);
    return exists;
}

int mount_access_check(struct mount *at, struct statbuf *stat, int mode) {
    if ((mode & AC_X) && S_ISREG(stat->mode) && (at->flags & MS_NOEXEC_))
        return _EACCES;
    // Devices, FIFOs and sockets are written to without a change of the file
    // system. One that is read-only itself comes before the permissions, a
    // mount of it that is, after them.
    bool changes = (mode & AC_W) && (S_ISREG(stat->mode) || S_ISDIR(stat->mode) || S_ISLNK(stat->mode));
    if (changes && (at->origin != NULL ? at->origin : at)->sb_readonly)
        return _EROFS;
    int err = access_check(stat, mode);
    return err == 0 && changes && !mount_writable(at) ? _EROFS : err;
}

int generic_accessat(struct fd *dirfd, const char *path_raw, int mode, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(dirfd, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;

    struct mount *at, *mount = mount_lookup(path, &at);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    if (err >= 0)
        err = mount_access_check(at, &stat, mode);
    mount_release(at);
    mount_release(mount);
    return err;
}

// path_normalize for a name that is to be made. One that is there already is
// EEXIST also with a slash after it, whatever it is.
static int path_normalize_new(struct fd *at, const char *path_raw, char *path) {
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err != _ENOTDIR || !ends_with_slash(path_raw))
        return err;
    char bare[MAX_PATH];
    strcpy(bare, path_raw);
    for (size_t n = strlen(bare); n > 1 && bare[n - 1] == '/'; n--)
        bare[n - 1] = '\0';
    return path_normalize(at, bare, path, N_SYMLINK_NOFOLLOW) == 0 && path_exists(path) ? _EEXIST : err;
}

// The error of a call that makes path_raw (path normalized) and got err: on a
// read-only mount a name that is taken is EEXIST, and one with a slash at the
// end that is not there ENOENT, before EROFS.
static int create_error(int err, const char *path_raw, const char *path) {
    if (err != _EROFS)
        return err;
    return path_exists(path) ? _EEXIST : ends_with_slash(path_raw) ? _ENOENT : _EROFS;
}

int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow_links) {
    char src[MAX_PATH];
    int err = path_normalize(src_at, src_raw, src, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    if (!path_exists(src))
        return _ENOENT;
    char dst[MAX_PATH];
    err = path_normalize_new(dst_at, dst_raw, dst);
    if (err < 0)
        return create_error(err, dst_raw, dst);
    if (ends_with_slash(dst_raw) && !path_exists(dst))
        return _ENOENT;
    char dst_full[MAX_PATH];
    strcpy(dst_full, dst);
    struct change change;
    err = change_begin(&change, dst);
    if (err < 0)
        return create_error(err, dst_raw, dst_full);
    struct mount *dst_mount = change.mount;
    struct mount *src_at_mount, *mount = mount_lookup(src, &src_at_mount);
    struct fsnotify_obj before;
    bool notify = fsnotify_active();
    if (notify)
        fsnotify_lookup(mount, src, &before);
    // Linux's protected hard links (fs.protected_hardlinks = 1): a file of
    // someone else is linked only when it is a regular file that is not
    // set-user-ID or set-group-ID and the caller may read and write it. A
    // link to a set-user-ID program would outlive its update or removal.
    struct statbuf src_stat;
    if (!fs_privileged() && mount->fs->stat != NULL && mount->fs->stat(mount, src, &src_stat) == 0 &&
            current->fsuid != src_stat.uid &&
            (!S_ISREG(src_stat.mode) || (src_stat.mode & S_ISUID) ||
             (src_stat.mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP) ||
             access_check(&src_stat, AC_R | AC_W) < 0))
        err = _EPERM;
    else if (src_at_mount != change.at)
        err = _EXDEV;
    else if (mount->fs->link == NULL)
        err = _EPERM;
    else
        err = mount->fs->link(mount, src, dst);
    if (notify && err >= 0)
        fsnotify_linked(&before, dst_mount, dst);
    mount_release(src_at_mount);
    mount_release(mount);
    change_end(&change);
    return err;
}

int generic_link_open(struct fd *file, struct fd *dst_at, const char *dst_raw) {
    char dst[MAX_PATH], dst_full[MAX_PATH];
    int err = path_normalize_new(dst_at, dst_raw, dst);
    if (err < 0)
        return create_error(err, dst_raw, dst);
    if (ends_with_slash(dst_raw) && !path_exists(dst))
        return _ENOENT;
    strcpy(dst_full, dst);
    struct change change;
    err = change_begin(&change, dst);
    if (err < 0)
        return create_error(err, dst_raw, dst_full);
    // As for any hard link: of someone else's file only if it is no program
    // with rights of its own, and may be read and written.
    struct statbuf stat;
    err = file->mount->fs->fstat(file, &stat);
    if (err == 0 && !fs_privileged() && current->fsuid != stat.uid &&
            (mode_has_priv(stat.mode) || (stat.mode & S_ISUID) || access_check(&stat, AC_R | AC_W) < 0))
        err = _EPERM;
    if (err == 0)
        err = fd_mount(file) != change.at ? _EXDEV : tmpfs_link_open(file, dst);
    if (err == 0 && fsnotify_active())
        fsnotify_created(change.mount, dst);
    change_end(&change);
    return err;
}

// Whether the last name of a path is "." or "..", which are not renamed.
static bool ends_with_dots(const char *path) {
    size_t n = strlen(path), dots = 0;
    while (n > 0 && path[n - 1] == '/')
        n--;
    while (n > 0 && path[n - 1] == '.')
        n--, dots++;
    return (dots == 1 || dots == 2) && (n == 0 || path[n - 1] == '/');
}

int generic_unlinkat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    if (ends_with_dots(path_raw)) {
        int found = path_normalize(at, path_raw, path, N_SYMLINK_FOLLOW);
        return found < 0 ? found : path_exists(path) ? _EISDIR : _ENOENT;
    }
    /* Include N_PARENT_DIR_REMOVE so path_normalize checks write permission
     * on the parent directory. This makes read-only bind mounts (whose
     * top-level directory is mode 0555 in meta.db) reject `rm` with EACCES
     * without needing any special case in fakefs. */
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_REMOVE);
    if (err < 0)
        return err;
    if (contains_mount_point(path)) {
        struct statbuf stat;
        return generic_statat(at, path_raw, &stat, false) == 0 && S_ISDIR(stat.mode) ? _EISDIR : _EBUSY;
    }
    struct change change;
    err = change_begin(&change, path);
    if (err < 0)
        return err;
    struct mount *mount = change.mount;
    struct fsnotify_obj before;
    bool notify = fsnotify_active();
    if (notify)
        fsnotify_lookup(mount, path, &before);
    err = _EPERM;
    if (mount->fs->unlink) {
        struct mount_names names;
        err = mount_names_begin(&names, mount, path, NULL, true);
        if (err == 0) {
            err = mount->fs->unlink(mount, path);
            mount_names_end(&names);
        }
    }
    // Linux answers unlink() on a directory with EISDIR; the macOS host says
    // EPERM. musl's remove() falls back to rmdir only on EISDIR, so with EPERM
    // remove() - and Java's File.delete() - never deletes a directory.
    // Checked only on failure, so a successful unlink costs nothing extra.
    if ((err == _EPERM || err == _EBUSY) && mount->fs->stat) {
        struct statbuf stat = {};
        if (mount->fs->stat(mount, path, &stat) == 0 && S_ISDIR(stat.mode))
            err = _EISDIR;
    }
    if (notify && err >= 0)
        fsnotify_unlinked(&before);
    change_end(&change);
    return err;
}

// The result of a rename to a name that a bind mount shows: 0 only when both
// are names of one file already, as rename changes nothing then.
static int rename_over_bound(struct mount *mount, const char *src, const char *dst) {
    struct statbuf from, to;
    int err = mount->fs->stat != NULL ? mount->fs->stat(mount, src, &from) : 0;
    if (err < 0 || mount->fs->stat == NULL)
        return err < 0 ? err : _EBUSY;
    return mount->fs->stat(mount, dst, &to) == 0 && from.inode == to.inode ? 0 : _EBUSY;
}

// rename on one mount: src and dst are relative to it, src_full and dst_full
// are not.
static int rename_in_mount(struct mount *mount, const char *src, const char *dst, const char *src_full,
        const char *dst_full, int flags) {
    bool dst_exists = path_exists(dst_full);
    if (((flags & (RENAME_NOREPLACE_ | RENAME_EXCHANGE_)) && !path_exists(src_full)) ||
            ((flags & RENAME_EXCHANGE_) && !dst_exists))
        return _ENOENT;
    if ((flags & RENAME_NOREPLACE_) && dst_exists)
        return _EEXIST;
    if (flags & RENAME_EXCHANGE_) {
        // Neither may go below the other.
        size_t src_len = strlen(src), dst_len = strlen(dst);
        if ((strncmp(src, dst, dst_len) == 0 && src[dst_len] == '/') ||
                (strncmp(dst, src, src_len) == 0 && dst[src_len] == '/'))
            return _EINVAL;
    }
    // Moving a directory to another directory rewrites its "..": that
    // needs write permission on the directory itself, as on Linux.
    struct statbuf src_stat;
    if (!fs_privileged() && mount->fs->stat != NULL &&
            mount->fs->stat(mount, src, &src_stat) == 0 && S_ISDIR(src_stat.mode)) {
        const char *src_slash = strrchr(src, '/'), *dst_slash = strrchr(dst, '/');
        size_t src_dir = src_slash ? (size_t) (src_slash - src) : 0;
        size_t dst_dir = dst_slash ? (size_t) (dst_slash - dst) : 0;
        if ((src_dir != dst_dir || strncmp(src, dst, src_dir) != 0) && access_check(&src_stat, AC_W) < 0)
            return _EACCES;
    }
    struct fsnotify_obj before_src, before_dst;
    bool notify = fsnotify_active();
    if (notify) {
        fsnotify_lookup(mount, src, &before_src);
        fsnotify_lookup(mount, dst, &before_dst);
    }
    struct mount_names names;
    int err = mount_names_begin(&names, mount, dst, src, !(flags & RENAME_EXCHANGE_));
    if (err == _EBUSY)
        return rename_over_bound(mount, src, dst);
    if (err < 0)
        return err;
    if (mount->fs->rename == NULL)
        err = _EPERM;
    else if (flags != 0)
        err = mount->fs->rename2 != NULL ? mount->fs->rename2(mount, src, dst, flags) : _EINVAL;
    else
        err = mount->fs->rename(mount, src, dst);
    if (err >= 0)
        mounts_renamed(mount, src, dst, flags & RENAME_EXCHANGE_);
    mount_names_end(&names);
    if (notify && err >= 0)
        fsnotify_renamed(&before_src, &before_dst);
    return err;
}

// The mount that has the directory a normalized path is in.
static struct mount *parent_mount(const char *path) {
    char parent[MAX_PATH];
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (slash != NULL)
        *slash = '\0';
    return mount_find(parent);
}

int generic_renameat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw) {
    return generic_renameat2(src_at, src_raw, dst_at, dst_raw, 0);
}

int generic_renameat2(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, int flags) {
    char src[MAX_PATH];
    /* Rename removes the src from its parent directory, so we also need
     * write permission on src's parent — not just dst's. EROFS waits: the
     * two may be on different mounts, which Linux finds first. */
    int err = path_normalize(src_at, src_raw, src, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_REMOVE);
    if (err < 0 && err != _EROFS)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE);
    if (err < 0 && err != _EROFS)
        return err;
    if (ends_with_dots(src_raw) || ends_with_dots(dst_raw))
        return ends_with_dots(src_raw) || !(flags & RENAME_NOREPLACE_) ? _EBUSY : _EEXIST;
    if (contains_mount_point(src) || contains_mount_point(dst)) {
        // A mount point is a name on the mount below it.
        struct mount *src_on = parent_mount(src), *dst_on = parent_mount(dst);
        err = src_on != dst_on ? _EXDEV : _EBUSY;
        mount_release(src_on);
        mount_release(dst_on);
        return err;
    }
    char src_full[MAX_PATH], dst_full[MAX_PATH];
    strcpy(src_full, src);
    strcpy(dst_full, dst);
    struct mount *src_at_mount, *dst_at_mount;
    struct mount *mount = mount_lookup(src, &src_at_mount), *dst_mount = mount_lookup(dst, &dst_at_mount);
    err = src_at_mount != dst_at_mount ? _EXDEV : 0;
    // Only a directory gets a name with a slash after it.
    struct statbuf moved;
    if (err == 0 && ends_with_slash(dst_raw) && !(flags & RENAME_EXCHANGE_) && mount->fs->stat != NULL) {
        err = mount->fs->stat(mount, src, &moved);
        if (err == 0 && !S_ISDIR(moved.mode))
            err = _ENOTDIR;
    }
    if (err == 0)
        err = mount_write_begin(src_at_mount);
    if (err == 0) {
        err = rename_in_mount(mount, src, dst, src_full, dst_full, flags);
        mount_write_end(src_at_mount);
    }
    mount_release(src_at_mount);
    mount_release(dst_at_mount);
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_symlinkat(const char *target, struct fd *at, const char *link_raw) {
    char link[MAX_PATH];
    if (target[0] == '\0')
        return _ENOENT;
    int err = path_normalize_new(at, link_raw, link);
    if (err < 0)
        return create_error(err, link_raw, link);
    if (ends_with_slash(link_raw) && !path_exists(link))
        return _ENOENT;
    char full[MAX_PATH];
    strcpy(full, link);
    struct change change;
    err = change_begin(&change, link);
    if (err < 0)
        return create_error(err, link_raw, full);
    struct mount *mount = change.mount;
    err = _EPERM;
    if (mount->fs->symlink)
        err = mount->fs->symlink(mount, target, link);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, link);
    change_end(&change);
    return err;
}

int generic_mknodat_excl(struct fd *at, const char *path_raw, mode_t_ mode, dev_t_ dev) {
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    if (S_ISDIR(mode))
        return _EPERM;
    if (!S_ISREG(mode) && !S_ISFIFO(mode) && !S_ISSOCK(mode) && !S_ISCHR(mode) && !S_ISBLK(mode))
        return _EINVAL;
    if (!superuser() && (S_ISBLK(mode) || S_ISCHR(mode)))
        return _EPERM;

    char path[MAX_PATH];
    int err = path_normalize_new(at, path_raw, path);
    if (err < 0)
        return create_error(err, path_raw, path);
    if (ends_with_slash(path_raw) && !path_exists(path))
        return _ENOENT;
    char full[MAX_PATH];
    strcpy(full, path);
    struct change change;
    err = change_begin(&change, path);
    if (err < 0)
        return create_error(err, path_raw, full);
    struct mount *mount = change.mount;
    err = _EPERM;
    if (mount->fs->mknod)
        err = mount->fs->mknod(mount, path, mode, dev);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, path);
    change_end(&change);
    return err;
}

int generic_mknodat(struct fd *at, const char *path, mode_t_ mode, dev_t_ dev) {
    int err = generic_mknodat_excl(at, path, mode, dev);
    if (err != _EEXIST)
        return err;
    struct statbuf stat;
    bool is_dir = false;
    if (generic_statat(at, path, &stat, false) == 0) {
        bool is_dev = S_ISCHR(mode) || S_ISBLK(mode);
        if ((stat.mode & S_IFMT) == (mode & S_IFMT) && (!is_dev || stat.rdev == dev)) {
            // The node stays, with the mode and owner asked for: a chmod or
            // chown of it in the guest lasts until the next start only.
            // Best effort: the node is there either way.
            if ((stat.mode & 07777) != (mode & 07777))
                generic_setattrat(at, path, make_attr(mode, mode & 07777), false);
            if (stat.uid != 0)
                generic_setattrat(at, path, make_attr(uid, 0), false);
            if (stat.gid != 0)
                generic_setattrat(at, path, make_attr(gid, 0), false);
            return 0;
        }
        is_dir = S_ISDIR(stat.mode);
    }
    // Something else holds the name: only the app's own start-up code
    // comes here, and it wants its node there.
    err = is_dir ? generic_rmdirat(at, path) : generic_unlinkat(at, path);
    if (err < 0 && err != _ENOENT)
        return err;
    return generic_mknodat_excl(at, path, mode, dev);
}

int generic_setattrat(struct fd *at, const char *path_raw, struct attr attr, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *at_mount, *mount = mount_lookup(path, &at_mount);
    struct statbuf existing;
    int stat_err = mount->fs->stat != NULL ? mount->fs->stat(mount, path, &existing) : _EPERM;
    bool have = stat_err == 0;
    // Nothing there, or nothing a size can be set of, comes before EROFS.
    int held = !have ? stat_err :
        attr.type == attr_size && S_ISDIR(existing.mode) ? _EISDIR :
        attr.type == attr_size && (attr.size < 0 || !S_ISREG(existing.mode)) ? _EINVAL :
        mount_write_begin(at_mount);
    err = _EPERM;
    // truncate() writes: counted as that, once the leases on the file are
    // given up.
    struct inode_data *written = NULL;
    // Linux's permission rules (the file systems that keep owners check
    // again where the change is made, against a file swapped in meanwhile).
    int denied = held;
    if (denied == 0 && attr.type == attr_size)
        denied = fs_privileged() ? 0 : access_check(&existing, AC_W);
    else if (denied == 0)
        denied = setattr_check(existing.uid, existing.gid, &attr);
    if (denied == 0 && attr.type == attr_size && counts_writers(mount)) {
        written = inode_get(mount, existing.inode);
        denied = written == NULL ? _ENOMEM : inode_write_begin(written);
        if (denied == 0) {
            denied = inode_lease_break(written, true, true);
            if (denied < 0)
                inode_write_end(written);
        }
        if (denied < 0 && written != NULL) {
            inode_release(written);
            written = NULL;
        }
    }
    if (denied < 0)
        err = denied;
    else if (attr.type == attr_size &&
            inode_is_executing(mount, existing.inode))
        err = _ETXTBSY; // truncate() of a running program's file
    else if (mount->fs->setattr)
        err = mount->fs->setattr(mount, path, attr);
    if (err >= 0)
        fs_priv_changed(&attr);
    // truncate() by someone other than root clears set-user-ID and
    // set-group-ID, as a write does.
    if (err >= 0 && attr.type == attr_size && !fs_privileged() && mode_has_priv(existing.mode))
        mount->fs->setattr(mount, path, make_kill_priv_attr());
    if (err >= 0 && fsnotify_active())
        fsnotify_path_changed(mount, path, attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_);
    if (written != NULL) {
        inode_write_end(written);
        inode_release(written);
    }
    if (held == 0)
        mount_write_end(at_mount);
    mount_release(at_mount);
    mount_release(mount);
    return err;
}

int generic_utime(struct fd *at, const char *path_raw, struct timespec atime, struct timespec mtime, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct change change;
    err = change_begin(&change, path);
    if (err < 0)
        return err;
    struct mount *mount = change.mount;
    err = _EPERM;
    if (mount->fs->utime)
        err = mount->fs->utime(mount, path, atime, mtime);
    if (err >= 0 && fsnotify_active())
        fsnotify_path_changed(mount, path, IN_ATTRIB_);
    change_end(&change);
    return err;
}

int generic_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    // A pipe or a socket has no place in a file system, and no times to keep.
    if (is_adhoc_fd(fd))
        return S_ISFIFO(fd->stat.mode) || S_ISSOCK(fd->stat.mode) ? 0 : _EPERM;
    const struct fs_ops *fs = fd->mount->fs;
    int err = mount_write_begin(fd_mount(fd));
    if (err < 0)
        return err;
    if (fs->futime != NULL && !(fd->flags & O_PATH_) && (S_ISREG(fd->type) || S_ISDIR(fd->type))) {
        err = fs->futime(fd, atime, mtime);
    } else {
        // A device, a FIFO, or a file only named (O_PATH): by its path.
        char path[MAX_PATH];
        err = fs->getpath(fd, path);
        if (err >= 0)
            err = fs->utime != NULL ? fs->utime(fd->mount, path, atime, mtime) : _EPERM;
    }
    mount_write_end(fd_mount(fd));
    if (err >= 0 && fsnotify_active())
        fsnotify_fd_event(fd, IN_ATTRIB_);
    return err;
}

ssize_t generic_readlinkat(struct fd *at, const char *path_raw, char *buf, size_t bufsize) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EINVAL;
    if (mount->fs->readlink)
        err = mount->fs->readlink(mount, path, buf, bufsize);
    mount_release(mount);
    return err;
}

int generic_mkdirat(struct fd *at, const char *path_raw, mode_t_ mode) {
    char path[MAX_PATH];
    int err = path_normalize_new(at, path_raw, path);
    if (err < 0)
        return err == _EROFS && path_exists(path) ? _EEXIST : err;
    char full[MAX_PATH];
    strcpy(full, path);
    struct change change;
    err = change_begin(&change, path);
    if (err < 0)
        return path_exists(full) ? _EEXIST : err;
    struct mount *mount = change.mount;
    err = _EPERM;
    if (mount->fs->mkdir)
        err = mount->fs->mkdir(mount, path, mode);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, path);
    change_end(&change);
    return err;
}

int generic_rmdirat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    size_t len = strlen(path_raw);
    while (len > 1 && path_raw[len - 1] == '/')
        len--;
    const char *last = path_raw + len;
    while (last > path_raw && last[-1] != '/')
        last--;
    size_t last_len = path_raw + len - last;
    if (last_len == 1 && last[0] == '.')
        return _EINVAL;
    if (last_len == 2 && last[0] == '.' && last[1] == '.')
        return _ENOTEMPTY;
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_REMOVE);
    if (err < 0)
        return err;
    if (contains_mount_point(path))
        return _EBUSY;
    struct change change;
    err = change_begin(&change, path);
    if (err < 0)
        return err;
    struct mount *mount = change.mount;
    struct fsnotify_obj before;
    bool notify = fsnotify_active();
    if (notify)
        fsnotify_lookup(mount, path, &before);
    err = _EPERM;
    if (mount->fs->rmdir) {
        struct mount_names names;
        err = mount_names_begin(&names, mount, path, NULL, true);
        if (err == 0) {
            err = mount->fs->rmdir(mount, path);
            mount_names_end(&names);
        } else if (err == _EBUSY && mount->fs->stat != NULL) {
            struct statbuf stat;
            if (mount->fs->stat(mount, path, &stat) == 0 && !S_ISDIR(stat.mode))
                err = _ENOTDIR;
        }
    }
    if (notify && err >= 0)
        fsnotify_unlinked(&before);
    change_end(&change);
    return err;
}

int generic_seek(struct fd *fd, off_t_ off, int whence, size_t size) {
    off_t_ new_off = fd->offset;
    if (whence == LSEEK_SET) {
        if (off < 0)
            return _EINVAL;
        fd->offset = off;
    } else if (whence == LSEEK_CUR) {
        if (__builtin_add_overflow(new_off, off, &new_off) || new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else if (whence == LSEEK_END) {
        new_off = size + off;
        if (new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else {
        return _EINVAL;
    }
    return 0;
}
