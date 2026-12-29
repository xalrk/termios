#include <string.h>
#include <sys/stat.h>
#include <limits.h>

#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"

// ARM64 stat conversion (128 bytes struct)
struct stat_arm64 stat_convert_arm64(struct statbuf stat) {
    struct stat_arm64 arm64stat = {};
    arm64stat.dev = stat.dev;
    arm64stat.ino = stat.inode;
    arm64stat.mode = stat.mode;
    arm64stat.nlink = stat.nlink;
    arm64stat.uid = stat.uid;
    arm64stat.gid = stat.gid;
    arm64stat.rdev = stat.rdev;
    arm64stat.__pad1 = 0;
    arm64stat.size = stat.size;
    arm64stat.blksize = stat.blksize;
    arm64stat.__pad2 = 0;
    arm64stat.blocks = stat.blocks;
    arm64stat.atime_ = stat.atime;
    arm64stat.atime_nsec = stat.atime_nsec;
    arm64stat.mtime_ = stat.mtime;
    arm64stat.mtime_nsec = stat.mtime_nsec;
    arm64stat.ctime_ = stat.ctime;
    arm64stat.ctime_nsec = stat.ctime_nsec;
    arm64stat.__unused4 = 0;
    arm64stat.__unused5 = 0;
    return arm64stat;
}

__thread bool stat_wants_btime;

// The mount of what statx is asked for, and whether it is what is mounted.
struct stat_mount {
    unsigned id;
    bool root;
};

// path is in the file system of mount.
static void stat_mount_set(struct stat_mount *seen, struct mount *mount, const char *path) {
    seen->id = mount->id;
    lock(&mounts_lock);
    seen->root = strcmp(path, mount->root != NULL ? mount->root : "") == 0;
    unlock(&mounts_lock);
}

static int statat(struct fd *at, const char *path_raw, struct statbuf *stat, bool follow_links, struct stat_mount *seen) {
    char path[MAX_PATH];
    path_link_pid = 0;
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    // /dev/stdin that is a pipe, and the like.
    if (err < 0 && path_link_pid != 0) {
        struct fd *fd FD_REF = task_fd_take(path_link_pid, path_link_fd, NULL, NULL, &err);
        if (fd == NULL)
            return err == _EPERM ? _EACCES : _ENOENT;
        memset(stat, 0, sizeof(*stat));
        if (seen != NULL)
            seen->id = fd_mount(fd)->id;
        return fd->mount->fs->fstat(fd, stat);
    }
    if (err < 0)
        return err;
    struct mount *mount, *on = NULL;
    if (seen != NULL) {
        mount = mount_lookup(path, &on);
        stat_mount_set(seen, on, path);
        mount_release(on);
    } else {
        mount = find_mount_and_trim_path(path);
    }
    memset(stat, 0, sizeof(*stat));
    err = mount->fs->stat(mount, path, stat);
    mount_release(mount);
    return err;
}

int generic_statat(struct fd *at, const char *path_raw, struct statbuf *stat, bool follow_links) {
    return statat(at, path_raw, stat, follow_links, NULL);
}

#define AT_NO_AUTOMOUNT_ 0x800
#define AT_STATX_SYNC_TYPE_ 0x6000

// TODO get rid of this and maybe everything else in the file
// AT_PWD, or the descriptor with a reference held: declare with FD_REF.
// An absolute path does not look at the descriptor.
static struct fd *at_fd(fd_t f, const char *path) {
    if (f == AT_FDCWD_ || path[0] == '/')
        return AT_PWD;
    return f_get_retained(f);
}

static dword_t sys_stat_path(fd_t at_f, addr_t path_addr, addr_t statbuf_addr, bool follow_links,
        bool empty_path) {
    int err;
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("stat(at=%d, path=\"%s\", statbuf=0x%x, follow_links=%d)", at_f, path, statbuf_addr, follow_links);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    struct statbuf stat = {};
    // AT_EMPTY_PATH with "": the descriptor itself, also an O_PATH one of a
    // symbolic link (libfuse's passthrough_ll reads attributes this way).
    if (empty_path && path[0] == '\0' && at != AT_PWD)
        err = at->mount->fs->fstat(at, &stat);
    else
        err = generic_statat(at, empty_path && path[0] == '\0' ? "." : path, &stat, follow_links);
    if (err < 0)
        return err;
    struct stat_arm64 arm64stat = stat_convert_arm64(stat);
    if (user_put(statbuf_addr, arm64stat))
        return _EFAULT;
    return 0;
}

dword_t sys_stat64(addr_t path_addr, addr_t statbuf_addr) {
    return sys_stat_path(AT_FDCWD_, path_addr, statbuf_addr, true, false);
}

dword_t sys_lstat64(addr_t path_addr, addr_t statbuf_addr) {
    return sys_stat_path(AT_FDCWD_, path_addr, statbuf_addr, false, false);
}

dword_t sys_fstatat64(fd_t at, addr_t path_addr, addr_t statbuf_addr, dword_t flags) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_NO_AUTOMOUNT_ | AT_EMPTY_PATH_))
        return _EINVAL;
    return sys_stat_path(at, path_addr, statbuf_addr, !(flags & AT_SYMLINK_NOFOLLOW_),
            flags & AT_EMPTY_PATH_);
}

dword_t sys_fstat64(fd_t fd_no, addr_t statbuf_addr) {
    STRACE("fstat64(%d, 0x%x)", fd_no, statbuf_addr);
    struct fd *fd FD_REF = f_get_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    struct statbuf stat = {};
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
    struct stat_arm64 arm64stat = stat_convert_arm64(stat);
    if (user_put(statbuf_addr, arm64stat))
        return _EFAULT;
    return 0;
}

dword_t sys_statx(fd_t at_f, addr_t path_addr, int_t flags, uint_t mask, addr_t statx_addr) {
    if ((mask & 0x80000000u) || // STATX__RESERVED
            (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_NO_AUTOMOUNT_ | AT_EMPTY_PATH_ | AT_STATX_SYNC_TYPE_)) ||
            (flags & AT_STATX_SYNC_TYPE_) == AT_STATX_SYNC_TYPE_)
        return _EINVAL;
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;

    STRACE("statx(at=%d, path=\"%s\", flags=%d, mask=%d, statx=0x%x)", at_f, path, flags, mask, statx_addr);

    struct statbuf stat = {};
    struct stat_mount seen = {0};
    stat_wants_btime = (mask & STATX_BTIME_) != 0;

    // AT_FDCWD with "" names the working directory, which has no descriptor
    // here: it takes the path branch below as ".".
    if ((flags & AT_EMPTY_PATH_) && strcmp(path, "") == 0 && at != AT_PWD) {
        struct fd *fd = at;
        int err = fd->mount->fs->fstat(fd, &stat);
        stat_wants_btime = false;
        if (err < 0)
            return err;
        char name[MAX_PATH + 1];
        seen.id = fd_mount(fd)->id;
        if (S_ISDIR(stat.mode) && fd->mount->fs->getpath != NULL && fd->mount->fs->getpath(fd, name) == 0)
            stat_mount_set(&seen, fd_mount(fd), name);
    } else {
        bool follow_links = !(flags & AT_SYMLINK_NOFOLLOW_);
        bool cwd = (flags & AT_EMPTY_PATH_) && path[0] == '\0';
        int err = statat(at, cwd ? "." : path, &stat, follow_links, &seen);
        stat_wants_btime = false;
        if (err < 0)
            return err;
    }

    // for now, ignore the requested mask and just fill in the same fields as stat returns
    struct statx_ statx = {};
    statx.mask = STATX_BASIC_STATS_ | STATX_MNT_ID_;
    statx.mnt_id = seen.id;
    if ((mask & STATX_BTIME_) && stat.has_btime) {
        statx.mask |= STATX_BTIME_;
        statx.btime.sec = stat.btime;
        statx.btime.nsec = stat.btime_nsec;
    }
    statx.attributes_mask = STATX_ATTR_MOUNT_ROOT_;
    statx.attributes = seen.root ? STATX_ATTR_MOUNT_ROOT_ : 0;
    statx.blksize = stat.blksize;
    statx.nlink = stat.nlink;
    statx.uid = stat.uid;
    statx.gid = stat.gid;
    statx.mode = stat.mode;
    statx.ino = stat.inode;
    statx.size = stat.size;
    statx.blocks = stat.blocks;
    statx.atime.sec = stat.atime;
    statx.atime.nsec = stat.atime_nsec;
    statx.mtime.sec = stat.mtime;
    statx.mtime.nsec = stat.mtime_nsec;
    statx.ctime.sec = stat.ctime;
    statx.ctime.nsec = stat.ctime_nsec;
    statx.rdev_major = dev_major(stat.rdev);
    statx.rdev_minor = dev_minor(stat.rdev);
    statx.dev_major = dev_major(stat.dev);
    statx.dev_minor = dev_minor(stat.dev);

    if (user_put(statx_addr, statx))
        return _EFAULT;
    return 0;
}
