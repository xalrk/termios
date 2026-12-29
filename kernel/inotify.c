// inotify system calls. The watch registry and event queues are in
// kernel/fsnotify.c.

#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/poll.h"
#include "fs/real.h"
#define ISH_INTERNAL
#include "fs/fake.h"

static const struct fd_ops inotify_ops;

#define IN_CLOEXEC_ O_CLOEXEC_
#define IN_NONBLOCK_ O_NONBLOCK_

// Every bit inotify_add_watch() accepts.
#define ADD_WATCH_BITS (IN_ALL_EVENTS_ | IN_ONLYDIR_ | IN_DONT_FOLLOW_ | IN_EXCL_UNLINK_ | \
        IN_MASK_CREATE_ | IN_MASK_ADD_ | IN_ONESHOT_)

fd_t sys_inotify_init1(int_t flags) {
    STRACE("inotify_init1(%#x)", flags);
    if (flags & ~(IN_CLOEXEC_|IN_NONBLOCK_))
        return _EINVAL;

    struct fsnotify_group *group = fsnotify_group_new();
    if (IS_ERR(group))
        return PTR_ERR(group);
    struct fd *fd = adhoc_fd_create_named(&inotify_ops, "inotify");
    if (fd == NULL) {
        fsnotify_group_close(group);
        return _ENOMEM;
    }
    fd->data = group;
    fd->stat.mode = 0600;
    fsnotify_group_attach_fd(group, fd);
    return f_install(fd, flags);
}

fd_t sys_inotify_init(void) {
    return sys_inotify_init1(0);
}

struct fsnotify_group *inotify_group(struct fd *fd) {
    if (fd->ops != &inotify_ops)
        return NULL;
    return fd->data;
}

// The host path behind a guest path, for the optional host-watch backend:
// on a realfs mount or in a bind-mounted folder, and only when it leads to
// the file itself inside the mount. A host link (watched with IN_DONT_FOLLOW)
// gets no host watch, since the host would watch where it leads.
static bool host_path_for(struct mount *mount, const char *path, char *out, size_t size) {
    if (mount->fs == &fakefs) {
        char joined[MAX_PATH];
        if (!fakefs_bind_mount_translate_path(path, joined, sizeof(joined)))
            return false;
    } else if (mount->fs != &realfs) {
        return false;
    }
    return realfs_contained_host_path(mount, path, out, size) == 0;
}

int_t sys_inotify_add_watch(fd_t inotify_f, addr_t path_addr, uint_t mask) {
    char raw[MAX_PATH];
    int path_err = user_read_path(path_addr, raw, sizeof(raw));
    if (path_err < 0)
        return path_err;
    STRACE("inotify_add_watch(%d, \"%s\", %#x)", inotify_f, raw, mask);
    if ((mask & IN_MASK_ADD_) && (mask & IN_MASK_CREATE_))
        return _EINVAL;
    // Linux accepts a mask with only flag bits (a watch that reports nothing
    // until IN_MASK_ADD widens it) and rejects one with no known bit at all.
    if (!(mask & (ADD_WATCH_BITS | IN_UNMOUNT_ | IN_Q_OVERFLOW_ | IN_IGNORED_ | IN_ISDIR_)))
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(inotify_f);
    if (fd == NULL)
        return _EBADF;
    struct fsnotify_group *group = inotify_group(fd);
    if (group == NULL)
        return _EINVAL;

    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, raw, path,
            mask & IN_DONT_FOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat;
    err = mount->fs->stat(mount, path, &stat);
    if (err == 0 && (mask & IN_ONLYDIR_) && !S_ISDIR(stat.mode))
        err = _ENOTDIR;
    if (err == 0)
        err = access_check(&stat, AC_R);
    if (err < 0) {
        mount_release(mount);
        return err;
    }
    char host_path[MAX_PATH];
    bool host = host_path_for(mount, path, host_path, sizeof(host_path));
    bool bind = host && mount->fs == &fakefs;
    // Consumes the mount reference.
    int wd = fsnotify_group_add_watch(group, mount, stat.inode, S_ISDIR(stat.mode),
            mask & ADD_WATCH_BITS, host ? host_path : NULL);
    if (wd > 0 && bind)
        fsnotify_note_bind_path(mount, stat.inode, path);
    return wd;
}

int_t sys_inotify_rm_watch(fd_t inotify_f, int_t wd) {
    STRACE("inotify_rm_watch(%d, %d)", inotify_f, wd);
    struct fd *fd FD_REF = f_get_retained(inotify_f);
    if (fd == NULL)
        return _EBADF;
    struct fsnotify_group *group = inotify_group(fd);
    if (group == NULL)
        return _EINVAL;
    return fsnotify_group_rm_watch(group, wd);
}

static ssize_t inotify_read(struct fd *fd, void *buf, size_t bufsize) {
    return fsnotify_group_read(fd->data, buf, bufsize, fd->flags & O_NONBLOCK_);
}

static int inotify_poll(struct fd *fd) {
    return fsnotify_group_pending_events(fd->data) > 0 ? POLL_READ : 0;
}

static ssize_t inotify_ioctl_size(int cmd) {
    if (cmd == FIONREAD_)
        return sizeof(dword_t);
    return -1;
}

static int inotify_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    size_t bytes = fsnotify_group_pending_bytes(fd->data);
    *(dword_t *) arg = bytes > INT32_MAX ? INT32_MAX : (dword_t) bytes;
    return 0;
}

static int inotify_close(struct fd *fd) {
    fsnotify_group_close(fd->data);
    return 0;
}

static const struct fd_ops inotify_ops = {
    .read = inotify_read,
    .poll = inotify_poll,
    .stays = true,
    .ioctl_size = inotify_ioctl_size,
    .ioctl = inotify_ioctl,
    .close = inotify_close,
};
