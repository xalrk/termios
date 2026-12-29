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

struct mount *find_mount_and_trim_path(char *path) {
    struct mount *mount = mount_find(path);
    char *dst = path;
    const char *src = path + strlen(mount->point);
    while (*src != '\0')
        *dst++ = *src++;
    *dst = '\0';
    return mount;
}

bool contains_mount_point(const char *path) {
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        int n = strlen(path);
        if (strncmp(path, mount->point, n) == 0 &&
                (mount->point[n] == '\0' || mount->point[n] == '/'))
            return true;
    }
    return false;
}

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
static atomic_uint priv_changes = 1;

void fs_priv_changed(struct attr *attr) {
    if (attr->type == attr_mode && (attr->mode & (S_ISUID | S_ISGID)))
        atomic_fetch_add(&priv_changes, 1);
}

void fd_priv_written(struct fd *fd) {
    unsigned changes = atomic_load(&priv_changes);
    if (atomic_load(&fd->priv_checked) == changes || fs_privileged())
        return;
    struct mount *mount = fd->mount;
    if ((fd->type != 0 && !S_ISREG(fd->type)) || (fd->flags & O_PATH_) || !(fd->flags & (O_WRONLY_ | O_RDWR_)) ||
            mount == NULL || mount->fs->fstat == NULL || mount->fs->fsetattr == NULL)
        return;
    struct statbuf stat;
    if (mount->fs->fstat(fd, &stat) < 0)
        return;
    if (mode_has_priv(stat.mode) &&
            mount->fs->fsetattr(fd, make_forced_attr(mode, setattr_chown_mode(stat.mode) & 07777)) < 0)
        return;
    atomic_store(&fd->priv_checked, changes);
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
    struct fd *writer = mount->fs->open(mount, path, O_WRONLY_, 0);
    if (IS_ERR(writer))
        return PTR_ERR(writer);
    mount_retain(mount);
    writer->mount = mount;
    struct statbuf found;
    int err = mount->fs->fstat(writer, &found);
    if (err >= 0)
        err = found.inode == stat->inode && S_ISREG(found.mode) ? mount->fs->fsetattr(writer, make_attr(size, 0)) : _ENOENT;
    fd_close(writer);
    return err;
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
    int normalize_flags = (flags & O_NOFOLLOW_ || exclusive ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW) |
        (flags & O_CREAT_ ? N_PARENT_DIR_WRITE : 0);
    int err = fs ? path_normalize_in_fs(fs, at, path_raw, path, normalize_flags) :
        how ? path_normalize_how(at, path_raw, path, normalize_flags | how->flags, how->in_root) :
        path_normalize(at, path_raw, path, normalize_flags);
    if (err < 0)
        return ERR_PTR(err);
    struct mount *mount = find_mount_and_trim_path(path);
    if (exclusive && mount->fs->stat != NULL) {
        struct statbuf existing;
        if (mount->fs->stat(mount, path, &existing) == 0 && S_ISLNK(existing.mode)) {
            mount_release(mount);
            return ERR_PTR(_EEXIST);
        }
    }
    // A running program's file is not truncated on open (ETXTBSY). Checked
    // before the open, which would truncate it; other opens for writing are
    // checked below, once the inode is known.
    bool for_writing = (flags & (O_WRONLY_ | O_RDWR_)) && !(flags & O_PATH_);
    if (for_writing && (flags & O_TRUNC_) && mount->fs->stat != NULL) {
        struct statbuf existing;
        if (mount->fs->stat(mount, path, &existing) == 0 && S_ISREG(existing.mode) &&
                inode_is_executing(mount, existing.inode)) {
            mount_release(mount);
            return ERR_PTR(_ETXTBSY);
        }
    }
    // A file this open creates is opened with the access asked for, whatever
    // its mode, as on Linux (open(O_CREAT | O_WRONLY, 0444) succeeds). That
    // it was missing a moment ago is not enough: another program, root's
    // too, may make it in between, and its file is not this one's to open
    // unchecked. So the file system is asked to make a new file or fail.
    // O_TRUNC needs write permission whatever the access mode, and the file
    // checked here may be replaced before the open as well: it is truncated
    // once it is open and checked.
    bool creates = false;
    bool truncates = (flags & O_TRUNC_) && !(flags & O_PATH_);
    bool checked = ((flags & O_CREAT_) || truncates) && mount->fs->stat != NULL;
    int open_flags = checked ? flags & ~O_TRUNC_ : flags;
    int tries = 0;
look_again:
    if (checked) {
        struct statbuf existing;
        bool missing = mount->fs->stat(mount, path, &existing) < 0;
        if (!missing && truncates && S_ISREG(existing.mode) && access_check(&existing, AC_W) < 0) {
            mount_release(mount);
            return ERR_PTR(_EACCES);
        }
        creates = missing && (flags & O_CREAT_) && tries < CREATE_TRIES;
    }
    struct fsnotify_obj before;
    bool notify = fsnotify_active() && (flags & (O_CREAT_ | O_TRUNC_));
    if (notify)
        fsnotify_lookup(mount, path, &before);
    unsigned changes = atomic_load(&priv_changes);
    struct fd *fd = mount->fs->open(mount, path, creates ? open_flags | O_EXCL_ : open_flags, mode);
    if (IS_ERR(fd) && PTR_ERR(fd) == _EEXIST && creates && !exclusive) {
        tries++;
        sched_yield();
        goto look_again;
    }
    if (IS_ERR(fd)) {
        // if an error happens after this point, fd_close will release the
        // mount, but right now we need to do it manually
        mount_release(mount);
        return fd;
    }
    fd->mount = mount;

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
    bool path_only = flags & O_PATH_;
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
        if (mount->flags & MS_NODEV_)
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
    err = _ETXTBSY;
    if (for_writing && S_ISREG(fd->type) && inode_is_executing(mount, stat.inode))
        goto error;
    // Opened for writing by someone other than root: a set-user-ID or
    // set-group-ID program loses those bits now, before any write, mapping
    // or copy into it (Linux clears them at the first write).
    if (for_writing && !creates && !fs_privileged() && mode_has_priv(stat.mode) &&
            mount->fs->fsetattr != NULL) {
        err = mount->fs->fsetattr(fd, make_forced_attr(mode, setattr_chown_mode(stat.mode) & 07777));
        if (err < 0)
            goto error;
        stat.mode = setattr_chown_mode(stat.mode);
    }
    if (for_writing && !mode_has_priv(stat.mode))
        atomic_store(&fd->priv_checked, changes);
    err = _ENOTDIR;
    if (!S_ISDIR(fd->type) && flags & O_DIRECTORY_)
        goto error;
    if (checked && truncates && !creates && S_ISREG(fd->type)) {
        err = truncate_opened(mount, path, fd, &stat);
        if (err < 0)
            goto error;
    }
    if (notify && before.mount != NULL) {
        fsnotify_opened(&before, fd); // IN_CREATE for a new file
        if (before.has_ino && flags & O_TRUNC_ && flags & (O_WRONLY_ | O_RDWR_) && S_ISREG(fd->type))
            fd->fsnotify_flags |= FSNOTIFY_FD_TRUNCATED; // reported after IN_OPEN
    }
    return fd;

error:
    fd_close(fd);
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

int generic_getpath(struct fd *fd, char *buf) {
    // Paths are resolved as strings. A lazily unmounted mount no longer has
    // a path: one built from its old mount point would name whatever is
    // there now, so a working directory or directory descriptor left inside
    // it resolves nothing (Linux would resolve inside the detached tree).
    if (fd->mount != NULL && fd->mount->detached)
        return _ENOENT;
    int err = fd->mount->fs->getpath(fd, buf);
    if (err < 0)
        return err;
    if (strlen(buf) + strlen(fd->mount->point) >= MAX_PATH)
        return _ENAMETOOLONG;
    memmove(buf + strlen(fd->mount->point), buf, strlen(buf) + 1);
    memcpy(buf, fd->mount->point, strlen(fd->mount->point));
    if (buf[0] == '\0')
        strcpy(buf, "/");
    return 0;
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

int generic_accessat(struct fd *dirfd, const char *path_raw, int mode, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(dirfd, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;

    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    mount_release(mount);
    if (err < 0)
        return err;
    return access_check(&stat, mode);
}

int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow_links) {
    char src[MAX_PATH];
    int err = path_normalize(src_at, src_raw, src, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (ends_with_slash(dst_raw) && !path_exists(dst))
        return _ENOENT;
    struct mount *mount = find_mount_and_trim_path(src);
    struct mount *dst_mount = find_mount_and_trim_path(dst);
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
    else if (mount != dst_mount)
        err = _EXDEV;
    else if (mount->fs->link == NULL)
        err = _EPERM;
    else
        err = mount->fs->link(mount, src, dst);
    if (notify && err >= 0)
        fsnotify_linked(&before, dst_mount, dst);
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_unlinkat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    /* Include N_PARENT_DIR_REMOVE so path_normalize checks write permission
     * on the parent directory. This makes read-only bind mounts (whose
     * top-level directory is mode 0555 in meta.db) reject `rm` with EACCES
     * without needing any special case in fakefs. */
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_REMOVE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    struct fsnotify_obj before;
    bool notify = fsnotify_active();
    if (notify)
        fsnotify_lookup(mount, path, &before);
    err = _EPERM;
    if (mount->fs->unlink)
        err = mount->fs->unlink(mount, path);
    // Linux answers unlink() on a directory with EISDIR; the macOS host says
    // EPERM. musl's remove() falls back to rmdir only on EISDIR, so with EPERM
    // remove() - and Java's File.delete() - never deletes a directory.
    // Checked only on failure, so a successful unlink costs nothing extra.
    if (err == _EPERM && mount->fs->stat) {
        struct statbuf stat = {};
        if (mount->fs->stat(mount, path, &stat) == 0 && S_ISDIR(stat.mode))
            err = _EISDIR;
    }
    if (notify && err >= 0)
        fsnotify_unlinked(&before);
    mount_release(mount);
    return err;
}

int generic_renameat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw) {
    return generic_renameat2(src_at, src_raw, dst_at, dst_raw, 0);
}

int generic_renameat2(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, int flags) {
    char src[MAX_PATH];
    /* Rename removes the src from its parent directory, so we also need
     * write permission on src's parent — not just dst's. */
    int err = path_normalize(src_at, src_raw, src, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_REMOVE);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE);
    if (err < 0)
        return err;
    if (contains_mount_point(src))
        return _EBUSY;
    if ((flags & RENAME_NOREPLACE_) && path_exists(src) && path_exists(dst))
        return _EEXIST;
    if (flags & RENAME_EXCHANGE_) {
        if (!path_exists(src) || !path_exists(dst))
            return _ENOENT;
        if (contains_mount_point(dst))
            return _EBUSY;
        // Neither may go below the other.
        size_t src_len = strlen(src), dst_len = strlen(dst);
        if ((strncmp(src, dst, dst_len) == 0 && src[dst_len] == '/') ||
                (strncmp(dst, src, src_len) == 0 && dst[src_len] == '/'))
            return _EINVAL;
    }
    struct mount *mount = find_mount_and_trim_path(src);
    struct mount *dst_mount = find_mount_and_trim_path(dst);
    // Moving a directory to another directory rewrites its "..": that
    // needs write permission on the directory itself, as on Linux.
    struct statbuf src_stat;
    if (!fs_privileged() && mount == dst_mount && mount->fs->stat != NULL &&
            mount->fs->stat(mount, src, &src_stat) == 0 && S_ISDIR(src_stat.mode)) {
        const char *src_slash = strrchr(src, '/'), *dst_slash = strrchr(dst, '/');
        size_t src_dir = src_slash ? (size_t) (src_slash - src) : 0;
        size_t dst_dir = dst_slash ? (size_t) (dst_slash - dst) : 0;
        if ((src_dir != dst_dir || strncmp(src, dst, src_dir) != 0) && access_check(&src_stat, AC_W) < 0) {
            mount_release(mount);
            mount_release(dst_mount);
            return _EACCES;
        }
    }
    struct fsnotify_obj before_src, before_dst;
    bool notify = fsnotify_active() && mount == dst_mount;
    if (notify) {
        fsnotify_lookup(mount, src, &before_src);
        fsnotify_lookup(mount, dst, &before_dst);
    }
    if (mount != dst_mount)
        err = _EXDEV;
    else if (mount->fs->rename == NULL)
        err = _EPERM;
    else if (flags != 0)
        err = mount->fs->rename2 != NULL ? mount->fs->rename2(mount, src, dst, flags) : _EINVAL;
    else
        err = mount->fs->rename(mount, src, dst);
    if (notify && err >= 0)
        fsnotify_renamed(&before_src, &before_dst);
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_symlinkat(const char *target, struct fd *at, const char *link_raw) {
    char link[MAX_PATH];
    if (target[0] == '\0')
        return _ENOENT;
    int err = path_normalize(at, link_raw, link, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (ends_with_slash(link_raw) && !path_exists(link))
        return _ENOENT;
    struct mount *mount = find_mount_and_trim_path(link);
    err = _EPERM;
    if (mount->fs->symlink)
        err = mount->fs->symlink(mount, target, link);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, link);
    mount_release(mount);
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
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (ends_with_slash(path_raw) && !path_exists(path))
        return _ENOENT;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EPERM;
    if (mount->fs->mknod)
        err = mount->fs->mknod(mount, path, mode, dev);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, path);
    mount_release(mount);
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
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EPERM;
    struct statbuf existing;
    bool have = mount->fs->stat != NULL && mount->fs->stat(mount, path, &existing) == 0;
    // Linux's permission rules (the file systems that keep owners check
    // again where the change is made, against a file swapped in meanwhile).
    int denied = 0;
    if (have && attr.type == attr_size) {
        if (S_ISDIR(existing.mode))
            denied = _EISDIR;
        else if (!fs_privileged() && access_check(&existing, AC_W) < 0)
            denied = _EACCES;
        else if (attr.size < 0)
            denied = _EINVAL;
        else if (!S_ISREG(existing.mode))
            denied = _EINVAL;
    } else if (have) {
        denied = setattr_check(existing.uid, existing.gid, &attr);
    }
    if (denied < 0)
        err = denied;
    else if (attr.type == attr_size && have && S_ISREG(existing.mode) &&
            inode_is_executing(mount, existing.inode))
        err = _ETXTBSY; // truncate() of a running program's file
    else if (mount->fs->setattr)
        err = mount->fs->setattr(mount, path, attr);
    if (err >= 0)
        fs_priv_changed(&attr);
    // truncate() by someone other than root clears set-user-ID and
    // set-group-ID, as a write does.
    if (err >= 0 && attr.type == attr_size && have && !fs_privileged() && mode_has_priv(existing.mode))
        mount->fs->setattr(mount, path, make_forced_attr(mode, setattr_chown_mode(existing.mode) & 07777));
    if (err >= 0 && fsnotify_active())
        fsnotify_path_changed(mount, path, attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_);
    mount_release(mount);
    return err;
}

int generic_utime(struct fd *at, const char *path_raw, struct timespec atime, struct timespec mtime, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EPERM;
    if (mount->fs->utime)
        err = mount->fs->utime(mount, path, atime, mtime);
    if (err >= 0 && fsnotify_active())
        fsnotify_path_changed(mount, path, IN_ATTRIB_);
    mount_release(mount);
    return err;
}

int generic_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    // A pipe or a socket has no place in a file system, and no times to keep.
    if (is_adhoc_fd(fd))
        return S_ISFIFO(fd->stat.mode) || S_ISSOCK(fd->stat.mode) ? 0 : _EPERM;
    const struct fs_ops *fs = fd->mount->fs;
    int err;
    if (fs->futime != NULL && !(fd->flags & O_PATH_) && (S_ISREG(fd->type) || S_ISDIR(fd->type))) {
        err = fs->futime(fd, atime, mtime);
    } else {
        // A device, a FIFO, or a file only named (O_PATH): by its path.
        char path[MAX_PATH];
        err = fs->getpath(fd, path);
        if (err < 0)
            return err;
        err = fs->utime != NULL ? fs->utime(fd->mount, path, atime, mtime) : _EPERM;
    }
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
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EPERM;
    if (mount->fs->mkdir)
        err = mount->fs->mkdir(mount, path, mode);
    if (err >= 0 && fsnotify_active())
        fsnotify_created(mount, path);
    mount_release(mount);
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
    struct mount *mount = find_mount_and_trim_path(path);
    struct fsnotify_obj before;
    bool notify = fsnotify_active();
    if (notify)
        fsnotify_lookup(mount, path, &before);
    err = _EPERM;
    if (mount->fs->rmdir)
        err = mount->fs->rmdir(mount, path);
    if (notify && err >= 0)
        fsnotify_unlinked(&before);
    mount_release(mount);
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
