#include "debug.h"
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "fs/fd.h"
#include "fs/fuse.h"
#include "fs/poll.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/pipe.h"
#include "fs/dev.h"
#include "kernel/resource.h"
#include "kernel/signal.h"
#include "fs/real.h"
#include "fs/mem.h"
#include "fs/sock.h"
#include "fs/tty.h"
#include "platform/platform.h"

// AT_PWD, or the descriptor with a reference held: declare with FD_REF. An
// absolute path does not look at the descriptor, not even at a bad one.
static struct fd *at_fd(fd_t f, const char *path) {
    if (f == AT_FDCWD_ || path[0] == '/')
        return AT_PWD;
    return f_get_retained(f);
}

static void apply_umask(mode_t_ *mode) {
    struct fs_info *fs = current->fs;
    current->makes_setgid_program = (*mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP);
    lock(&fs->lock);
    *mode &= ~fs->umask;
    unlock(&fs->lock);
}

bool current_in_group(uid_t_ gid) {
    if (current->fsgid == gid)
        return true;
    unsigned n = current->ngroups < MAX_GROUPS ? current->ngroups : MAX_GROUPS;
    for (unsigned i = 0; i < n; i++)
        if (current->groups[i] == gid)
            return true;
    return false;
}

int access_check(struct statbuf *stat, int check) {
    if (check == 0) return 0;
    // Root may do anything but run a file that no one may run.
    if (fs_superuser())
        return (check & AC_X) && !S_ISDIR(stat->mode) && !(stat->mode & 0111) ? _EACCES : 0;
    // Align check with the correct bits in mode: the owner's bits for the
    // owner, the group's for a member of the group (supplementary groups
    // included), the others' for everyone else.
    if (current->fsuid == stat->uid) {
        check <<= 6;
    } else if (current_in_group(stat->gid)) {
        check <<= 3;
    }
    // Every bit asked for must be granted: O_RDWR needs read and write.
    if ((stat->mode & check) != (dword_t) check)
        return _EACCES;
    return 0;
}

uid_t_ new_file_gid(mode_t_ dir_mode, uid_t_ dir_gid, mode_t_ *mode) {
    if (!(dir_mode & S_ISGID))
        return current != NULL ? current->fsgid : 0;
    if (S_ISDIR(*mode))
        *mode |= S_ISGID;
    else if ((*mode & S_ISGID) && current != NULL && (current->makes_setgid_program || (*mode & S_IXGRP)) &&
            !fs_superuser() && !current_in_group(dir_gid))
        // Or anyone could make a program that runs as the group. As on Linux,
        // the mode asked for counts: a umask that takes the group's execution
        // away does not keep the bit.
        *mode &= ~S_ISGID;
    return dir_gid;
}

// Who may change the owner, group or mode of a file, as on Linux: root
// anything; the owner the mode, and the group to one of the owner's own
// groups; nobody else anything. A mode from someone outside the file's
// group loses S_ISGID (attr->mode is changed). Sizes are checked elsewhere.
int setattr_check(uid_t_ uid, uid_t_ gid, struct attr *attr) {
    if (current == NULL || fs_superuser() || attr->forced)
        return 0;
    switch (attr->type) {
    case attr_uid:
        // Only a chown to the owner it already has, by that owner.
        if (current->fsuid != uid || attr->uid != uid)
            return _EPERM;
        return 0;
    case attr_gid:
        if (current->fsuid != uid || (attr->gid != gid && !current_in_group(attr->gid)))
            return _EPERM;
        return 0;
    case attr_mode:
        if (current->fsuid != uid)
            return _EPERM;
        if (!current_in_group(gid))
            attr->mode &= ~S_ISGID;
        return 0;
    case attr_size:
        return 0;
    }
    return 0;
}

// What a change of owner or group leaves of a mode, as on Linux (for root
// too): a file that is not a directory loses S_ISUID, and S_ISGID when its
// group may run it (without that bit S_ISGID marks mandatory locking).
mode_t_ setattr_chown_mode(mode_t_ mode) {
    if (S_ISDIR(mode))
        return mode;
    mode &= ~S_ISUID;
    if (mode & S_IXGRP)
        mode &= ~S_ISGID;
    return mode;
}

#define AT_EACCESS_ 0x200

static int fd_access(struct fd *fd, int mode) {
    struct statbuf stat = {};
    int err = fd->mount->fs->fstat(fd, &stat);
    return err < 0 ? err : mount_access_check(fd_mount(fd), &stat, mode);
}

dword_t sys_access(addr_t path_addr, dword_t mode) {
    return sys_faccessat2(AT_FDCWD_, path_addr, mode, 0);
}
// The old call takes no flags: what is in their register means nothing.
dword_t sys_faccessat(fd_t at_f, addr_t path_addr, mode_t_ mode, dword_t UNUSED(flags)) {
    return sys_faccessat2(at_f, path_addr, mode, 0);
}
dword_t sys_faccessat2(fd_t at_f, addr_t path_addr, mode_t_ mode, dword_t flags) {
    if ((mode & ~(AC_R | AC_W | AC_X)) || (flags & ~(AT_EACCESS_ | AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_)))
        return _EINVAL;
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    STRACE("faccessat(%d, \"%s\", 0x%x, %d)", at_f, path, mode, flags);

    bool follow_links = !(flags & AT_SYMLINK_NOFOLLOW_);
    bool by_fd = (flags & AT_EMPTY_PATH_) && path[0] == '\0';
    if (by_fd && at == AT_PWD)
        strcpy(path, "."), by_fd = false;
    if (flags & AT_EACCESS_)
        return by_fd ? fd_access(at, mode) : generic_accessat(at, path, mode, follow_links);

    uid_t_ uid_tmp = current->euid, fsuid_tmp = current->fsuid;
    uid_t_ gid_tmp = current->egid, fsgid_tmp = current->fsgid;
    current->euid = current->fsuid = current->uid;
    current->egid = current->fsgid = current->gid;
    int err = by_fd ? fd_access(at, mode) : generic_accessat(at, path, mode, follow_links);
    current->euid = uid_tmp;
    current->egid = gid_tmp;
    current->fsuid = fsuid_tmp;
    current->fsgid = fsgid_tmp;
    return err;
}

// A standard input or output of the host's that the app gave the first
// program (a Shortcuts command, the command-line build).
static struct fd *reopen_host_stdio(struct fd *old, int flags) {
    int have = fcntl(old->real_fd, F_GETFL);
    struct stat host;
    if (have < 0 || fstat(old->real_fd, &host) < 0)
        return ERR_PTR(errno_map());
    if ((flags & O_CREAT_) && (flags & O_EXCL_))
        return ERR_PTR(_EEXIST);
    if (flags & O_DIRECTORY_)
        return ERR_PTR(_ENOTDIR);
    if ((flags & O_PATH_) || S_ISSOCK(host.st_mode))
        return NULL;
    int access = (flags & O_ACCMODE_) == O_WRONLY_ ? O_WRONLY : (flags & O_ACCMODE_) == O_RDWR_ ? O_RDWR : O_RDONLY;
    bool regular = S_ISREG(host.st_mode);
    // The guest has no owner or mode to check the host's file by: never more
    // access than the descriptor has.
    int had = have & O_ACCMODE;
    if (!S_ISFIFO(host.st_mode) && had != O_RDWR && had != access)
        return ERR_PTR(_EACCES);
    int extra = (flags & O_NONBLOCK_ ? O_NONBLOCK : 0) | (flags & O_APPEND_ ? O_APPEND : 0) |
        (regular && (flags & O_TRUNC_) && access != O_RDONLY ? O_TRUNC : 0);
    int host_fd = -1;
#if defined(__linux__)
    char name[64];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", old->real_fd);
    host_fd = open(name, access | extra | O_CLOEXEC | O_NOCTTY);
#else
    // Darwin finds a file again by its path only, and a pipe not at all.
    char name[MAX_PATH];
    if (regular && platform_fd_get_path(old->real_fd, name, sizeof(name)) >= 0) {
        struct stat found;
        host_fd = open(name, access | (extra & ~O_TRUNC) | O_CLOEXEC | O_NOFOLLOW);
        if (host_fd >= 0 && (fstat(host_fd, &found) < 0 || found.st_dev != host.st_dev || found.st_ino != host.st_ino)) {
            close(host_fd);
            host_fd = -1;
        }
    }
#endif
    // Else the same open file again: with the access it has, and its position
    // and flags shared.
    if (host_fd < 0) {
        int mode = have & O_ACCMODE;
        if (mode != O_RDWR && mode != access)
            return ERR_PTR(S_ISFIFO(host.st_mode) ? _ENXIO : _EACCES);
        host_fd = fcntl(old->real_fd, F_DUPFD_CLOEXEC, 3);
        if (host_fd < 0)
            return ERR_PTR(errno_map());
    }
#if !defined(__linux__)
    if ((extra & O_TRUNC) && ftruncate(host_fd, 0) < 0) {
        int err = errno_map();
        close(host_fd);
        return ERR_PTR(err);
    }
#endif
    struct fd *fd = adhoc_fd_create(&realfs_fdops);
    if (fd == NULL) {
        close(host_fd);
        return ERR_PTR(_ENOMEM);
    }
    fd->real_fd = host_fd;
    fd->stat = old->stat;
    return fd;
}

// Opens the file old is open on again: NULL when its path is the way, or when
// it is of a kind that cannot be opened (a socket, an eventfd).
static struct fd *reopen_fd(struct fd *old, int flags) {
    if (fd_pipe(old) != NULL)
        return pipe_reopen(old, flags);
    if (is_adhoc_fd(old))
        return old->ops == &realfs_fdops ? reopen_host_stdio(old, flags) : NULL;
    return tmpfs_reopen(old, flags);
}

// The descriptor of this process that path, /proc/self/fd/N, names, or NULL.
static struct fd *own_fd_named(const char *path) {
    int n, end = 0;
    if ((sscanf(path, "/proc/self/fd/%d%n", &n, &end) != 1 || path[end] != '\0') &&
            (sscanf(path, "/dev/fd/%d%n", &n, &end) != 1 || path[end] != '\0')) {
        int pid;
        if (sscanf(path, "/proc/%d/fd/%d%n", &pid, &n, &end) != 2 || path[end] != '\0' || pid != current->tgid)
            return NULL;
    }
    return f_get_retained(n);
}

// /proc/self/fd/N names the open file itself: one without a path, which
// reading the link could not find again, is opened from its descriptor.
static struct fd *reopen_own_fd(const char *path, int flags) {
    if (flags & O_NOFOLLOW_)
        return NULL;
    struct fd *old FD_REF = own_fd_named(path);
    // A link opened itself (O_PATH with O_NOFOLLOW) is not followed further.
    if (old != NULL && S_ISLNK(old->type) && !(flags & O_PATH_))
        return ERR_PTR(_ELOOP);
    return old == NULL ? NULL : reopen_fd(old, flags);
}

// The same for a name the walk of a path ended at (path_link_pid): another
// process's descriptor, or a link such as /dev/stdout to one of our own.
static struct fd *reopen_linked_fd(int flags) {
    int err;
    struct fd *old FD_REF = task_fd_take(path_link_pid, path_link_fd, NULL, NULL, &err);
    if (old == NULL)
        return ERR_PTR(err == _EPERM ? _EACCES : _ENOENT);
    struct fd *fd = reopen_fd(old, flags);
    return fd == NULL ? ERR_PTR(_ENXIO) : fd;
}

// Hands a file just opened to the program.
static fd_t open_install(struct fd *fd, dword_t flags) {
    if (!(flags & O_PATH_)) {
        fd->fsnotify_flags |= FSNOTIFY_FD_OPENED;
        if (fsnotify_active()) {
            fsnotify_fd_event(fd, IN_OPEN_);
            if (fd->fsnotify_flags & FSNOTIFY_FD_TRUNCATED)
                fsnotify_fd_event(fd, IN_MODIFY_);
        }
    }
    return f_install(fd, flags);
}

static fd_t do_openat(fd_t at_f, addr_t path_addr, dword_t flags, mode_t_ mode, const struct open_walk *how) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("openat(%d, \"%s\", 0x%x, 0x%x)", at_f, path, flags, mode);

    if (flags & (O_CREAT_ | O_TMPFILE_BIT_))
        apply_umask(&mode);

    struct fd *at FD_REF = at_fd(at_f, how != NULL && (how->in_root || (how->flags & N_BENEATH)) ? "" : path);
    if (at == NULL) {
        return _EBADF;
    }
    if (flags & (O_CREAT_ | O_TRUNC_)) {
        int err = fd_check_free();
        if (err < 0)
            return err;
    }
    path_link_pid = 0;
    struct fd *fd = how == NULL && (path[1] == 'p' || path[1] == 'd') ? reopen_own_fd(path, flags) : NULL;
    if (fd == NULL)
        fd = generic_openat_how(at, path, flags, mode, how);
    if (IS_ERR(fd) && path_link_pid != 0)
        fd = reopen_linked_fd(flags);
    if (IS_ERR(fd)) {
        return PTR_ERR(fd);
    }
    return open_install(fd, flags);
}

fd_t sys_openat(fd_t at_f, addr_t path_addr, dword_t flags, mode_t_ mode) {
    return do_openat(at_f, path_addr, flags, mode & 07777, NULL);
}

fd_t sys_open(addr_t path_addr, dword_t flags, mode_t_ mode) {
    return sys_openat(AT_FDCWD_, path_addr, flags, mode);
}

struct open_how_ {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

#define RESOLVE_NO_XDEV_ 0x01
#define RESOLVE_NO_MAGICLINKS_ 0x02
#define RESOLVE_NO_SYMLINKS_ 0x04
#define RESOLVE_BENEATH_ 0x08
#define RESOLVE_IN_ROOT_ 0x10
#define RESOLVE_CACHED_ 0x20

// Every flag open(2) knows: the ones of kernel/fs.h, O_DSYNC, O_ASYNC,
// O_SYNC and O_TMPFILE.
#define VALID_OPEN_FLAGS_ (O_ACCMODE_ | O_CREAT_ | O_EXCL_ | O_NOCTTY_ | O_TRUNC_ | O_APPEND_ | O_NONBLOCK_ | \
        O_DIRECTORY_ | O_NOFOLLOW_ | O_DIRECT_ | O_LARGEFILE_ | O_NOATIME_ | O_CLOEXEC_ | O_PATH_ | \
        (1 << 12) | (1 << 13) | (1 << 20) | (1 << 22))

fd_t sys_openat2(fd_t at_f, addr_t path_addr, addr_t how_addr, size_t size) {
    STRACE("openat2(%d, %#x, %#x, %#zx)", at_f, path_addr, how_addr, size);
    if (size < sizeof(struct open_how_))
        return _EINVAL;
    if (size > PAGE_SIZE)
        return _E2BIG;
    struct open_how_ how;
    if (user_read(how_addr, &how, sizeof(how)))
        return _EFAULT;
    // A longer struct is a newer one: fine as long as it asks for nothing.
    for (size_t i = sizeof(how); i < size; i++) {
        byte_t extra;
        if (user_get(how_addr + i, extra))
            return _EFAULT;
        if (extra != 0)
            return _E2BIG;
    }
    if ((how.flags & ~(uint64_t) VALID_OPEN_FLAGS_) || (how.resolve & ~(uint64_t) (RESOLVE_NO_XDEV_ |
            RESOLVE_NO_MAGICLINKS_ | RESOLVE_NO_SYMLINKS_ | RESOLVE_BENEATH_ | RESOLVE_IN_ROOT_ | RESOLVE_CACHED_)))
        return _EINVAL;
    if ((how.resolve & RESOLVE_BENEATH_) && (how.resolve & RESOLVE_IN_ROOT_))
        return _EINVAL;
    if (how.flags & (O_CREAT_ | O_TMPFILE_BIT_) ? how.mode & ~(uint64_t) 07777 : how.mode != 0)
        return _EINVAL;
    if ((how.flags & O_PATH_) && (how.flags & ~(uint64_t) (O_PATH_ | O_DIRECTORY_ | O_NOFOLLOW_ | O_CLOEXEC_)))
        return _EINVAL;
    // Nothing here is known to be answered without waiting.
    if (how.resolve & RESOLVE_CACHED_)
        return how.flags & (O_TRUNC_ | O_CREAT_ | O_TMPFILE_BIT_) ? _EINVAL : _EAGAIN;
    struct open_walk walk = {
        .flags = (how.resolve & RESOLVE_NO_XDEV_ ? N_NO_XDEV : 0) |
            (how.resolve & RESOLVE_NO_MAGICLINKS_ ? N_NO_MAGICLINKS : 0) |
            (how.resolve & RESOLVE_NO_SYMLINKS_ ? N_NO_SYMLINKS : 0) |
            (how.resolve & RESOLVE_BENEATH_ ? N_BENEATH : 0),
        .in_root = how.resolve & RESOLVE_IN_ROOT_,
    };
    return do_openat(at_f, path_addr, (dword_t) how.flags, (mode_t_) how.mode, &walk);
}

// File handles: name_to_handle_at gives a file a name of bytes that stays good
// when it is moved, and that open_by_handle_at, for root only, opens. Only for
// file systems on which an inode number with its key is one file for good.
#define MAX_HANDLE_SZ_ 128
#define HANDLE_FILE_ 1    // handle_data
#define HANDLE_ID_ONLY_ 2 // the same, to compare only (AT_HANDLE_FID)
#define AT_HANDLE_MNT_ID_UNIQUE_ 0x001
#define AT_HANDLE_CONNECTABLE_ 0x002
#define AT_HANDLE_FID_ 0x200

struct handle_head {
    dword_t bytes;
    int_t type;
};
struct handle_data {
    uint64_t inode, key;
};

int_t sys_name_to_handle_at(fd_t at_f, addr_t path_addr, addr_t handle_addr, addr_t mount_id_addr, int_t flags) {
    if ((flags & ~(AT_SYMLINK_FOLLOW_ | AT_EMPTY_PATH_ | AT_HANDLE_MNT_ID_UNIQUE_ | AT_HANDLE_CONNECTABLE_ | AT_HANDLE_FID_)) ||
            ((flags & AT_HANDLE_FID_) && (flags & AT_HANDLE_CONNECTABLE_)))
        return _EINVAL;
    char path[MAX_PATH];
    int err = user_read_path(path_addr, path, sizeof(path));
    if (err < 0)
        return err;
    STRACE("name_to_handle_at(%d, \"%s\", %#x, %#x, %#x)", at_f, path, handle_addr, mount_id_addr, flags);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    struct fd *file FD_REF = NULL;
    if (path[0] == '\0' && (flags & AT_EMPTY_PATH_)) {
        file = at == AT_PWD ? generic_open(".", O_PATH_, 0) : fd_retain(at);
    } else {
        file = generic_openat(at, path, O_PATH_ | (flags & AT_SYMLINK_FOLLOW_ ? 0 : O_NOFOLLOW_), 0);
    }
    if (IS_ERR(file)) {
        err = PTR_ERR(file);
        file = NULL;
        return err;
    }
    struct handle_data data = {.inode = file->inode != NULL ? file->inode->number : 0};
    err = fd_handle_key(file, &data.key);
    // One only to compare needs no way back to the file.
    if (err == _EOPNOTSUPP && (flags & AT_HANDLE_FID_) && file->inode != NULL)
        err = 0;
    if (err < 0)
        return err;
    struct handle_head head;
    if (user_get(handle_addr, head))
        return _EFAULT;
    if (head.bytes > MAX_HANDLE_SZ_)
        return _EINVAL;
    bool fits = head.bytes >= sizeof(data);
    head.bytes = sizeof(data);
    head.type = flags & AT_HANDLE_FID_ ? HANDLE_ID_ONLY_ : HANDLE_FILE_;
    uint64_t mount_id = fd_mount(file)->id;
    int_t short_id = (int_t) mount_id;
    if (flags & AT_HANDLE_MNT_ID_UNIQUE_ ? user_put(mount_id_addr, mount_id) : user_put(mount_id_addr, short_id))
        return _EFAULT;
    if (user_put(handle_addr, head) || (fits && user_write(handle_addr + sizeof(head), &data, sizeof(data))))
        return _EFAULT;
    return fits ? 0 : _EOVERFLOW;
}

fd_t sys_open_by_handle_at(fd_t mount_f, addr_t handle_addr, dword_t flags) {
    STRACE("open_by_handle_at(%d, %#x, %#x)", mount_f, handle_addr, flags);
    struct handle_head head;
    if (user_get(handle_addr, head))
        return _EFAULT;
    if (head.bytes == 0 || head.bytes > MAX_HANDLE_SZ_)
        return _EINVAL;
    struct fd *at FD_REF = at_fd(mount_f, "");
    if (at == NULL)
        return _EBADF;
    // A handle can be guessed, and leads past the permissions of every
    // directory on the way.
    if (!fs_superuser() || !(task_cap_effective(current) >> CAP_DAC_READ_SEARCH_ & 1))
        return _EPERM;
    struct handle_data data;
    if (head.type != HANDLE_FILE_ || head.bytes != sizeof(data))
        return _ESTALE;
    if (user_read(handle_addr + sizeof(head), &data, sizeof(data)))
        return _EFAULT;
    struct fd *in FD_REF = at == AT_PWD ? generic_open(".", O_PATH_, 0) : fd_retain(at);
    if (IS_ERR(in)) {
        int err = PTR_ERR(in);
        in = NULL;
        return err;
    }
    struct fd *fd = generic_open_handle(in, (ino_t) data.inode, data.key, (int) flags);
    return IS_ERR(fd) ? PTR_ERR(fd) : open_install(fd, flags);
}

#define MFD_CLOEXEC_ 0x0001U
#define MFD_ALLOW_SEALING_ 0x0002U
#define MFD_NOEXEC_SEAL_ 0x0008U
#define MFD_EXEC_ 0x0010U

int_t sys_memfd_create(addr_t name_addr, uint_t flags) {
    char name[256];
    int name_err = name_addr != 0 ? user_read_string(name_addr, name, sizeof(name)) : 0;
    STRACE("memfd_create(\"%s\", %#x)", name_addr && (name_err == 0 || name_err == 2) ? name : "", flags);
    if ((flags & ~(MFD_CLOEXEC_ | MFD_ALLOW_SEALING_ | MFD_NOEXEC_SEAL_ | MFD_EXEC_)) ||
            ((flags & MFD_NOEXEC_SEAL_) && (flags & MFD_EXEC_)))
        return _EINVAL;
    if (name_addr == 0)
        return _EFAULT;
    if (name_err != 0 && name_err != 2)
        return _EFAULT;
    if (name_err == 2 || strlen(name) > 249) // Linux: at most 249 bytes
        return _EINVAL;
    // A tmpfs file: resizable, mappable, and its pages charged like tmpfs.
    struct fd *fd = tmpfs_memfd_create(name, flags & (MFD_ALLOW_SEALING_ | MFD_NOEXEC_SEAL_));
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    return f_install(fd, (flags & MFD_CLOEXEC_) ? O_CLOEXEC_ : 0);
}

dword_t sys_readlinkat(fd_t at_f, addr_t path_addr, addr_t buf_addr, dword_t bufsize) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("readlinkat(%d, \"%s\", %#x, %#x)", at_f, path, buf_addr, bufsize);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    if ((int_t) bufsize <= 0)
        return _EINVAL;
    // A link target is at most a path: a larger buffer needs no more room
    // (and a guest-chosen size must not size a stack array).
    if (bufsize > MAX_PATH)
        bufsize = MAX_PATH;
    char buf[MAX_PATH];
    // "" is the link a descriptor names (O_PATH with O_NOFOLLOW).
    if (path[0] == '\0' && at != AT_PWD) {
        if (!S_ISLNK(at->type))
            return _ENOENT;
        int err = generic_getpath(at, path);
        if (err < 0)
            return err;
    }
    ssize_t size = generic_readlinkat(path[0] == '/' ? AT_PWD : at, path, buf, bufsize);
    if (size >= 0) {
        STRACE(" \"%.*s\"", size, buf);
        if (user_write(buf_addr, buf, size))
            return _EFAULT;
    }
    return size;
}

dword_t sys_readlink(addr_t path_addr, addr_t buf_addr, dword_t bufsize) {
    return sys_readlinkat(AT_FDCWD_, path_addr, buf_addr, bufsize);
}

dword_t sys_linkat(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr, dword_t flags) {
    if (flags & ~(AT_SYMLINK_FOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    char src[MAX_PATH];
    int path_err = user_read_path(src_addr, src, sizeof(src));
    if (path_err < 0)
        return path_err;
    char dst[MAX_PATH];
    path_err = user_read_path(dst_addr, dst, sizeof(dst));
    if (path_err < 0)
        return path_err;
    STRACE("linkat(%d, \"%s\", %d, \"%s\")", src_at_f, src, dst_at_f, dst);
    struct fd *src_at FD_REF = at_fd(src_at_f, src);
    if (src_at == NULL)
        return _EBADF;
    struct fd *dst_at FD_REF = at_fd(dst_at_f, dst);
    if (dst_at == NULL)
        return _EBADF;
    // AT_EMPTY_PATH: the file the descriptor has open, by the name it has.
    if ((flags & AT_EMPTY_PATH_) && src[0] == '\0') {
        if (src_at == AT_PWD || S_ISDIR(src_at->type))
            return _EPERM;
        if (tmpfs_is_nameless(src_at))
            return generic_link_open(src_at, dst_at, dst);
        int err = generic_getpath(src_at, src);
        if (err < 0)
            return err;
        return generic_linkat(AT_PWD, src, dst_at, dst, false);
    }
    // The link of a descriptor in /proc, how a file made with O_TMPFILE gets
    // its name.
    if (flags & AT_SYMLINK_FOLLOW_) {
        struct fd *own FD_REF = own_fd_named(src);
        if (own != NULL && tmpfs_is_nameless(own))
            return generic_link_open(own, dst_at, dst);
    }
    return generic_linkat(src_at, src, dst_at, dst, flags & AT_SYMLINK_FOLLOW_);
}

dword_t sys_link(addr_t src_addr, addr_t dst_addr) {
    return sys_linkat(AT_FDCWD_, src_addr, AT_FDCWD_, dst_addr, 0);
}

#define AT_REMOVEDIR_ 0x200
dword_t sys_unlinkat(fd_t at_f, addr_t path_addr, int_t flags) {
    if (flags & ~AT_REMOVEDIR_)
        return _EINVAL;
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("unlinkat(%d, \"%s\", %d)", at_f, path, flags);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    if (flags & AT_REMOVEDIR_)
        return generic_rmdirat(at, path);
    else
        return generic_unlinkat(at, path);
}

dword_t sys_unlink(addr_t path_addr) {
    return sys_unlinkat(AT_FDCWD_, path_addr, 0);
}

dword_t sys_renameat2(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr, int_t flags) {
    if ((flags & ~(RENAME_NOREPLACE_ | RENAME_EXCHANGE_)) || flags == (RENAME_NOREPLACE_ | RENAME_EXCHANGE_))
        return _EINVAL;
    char src[MAX_PATH];
    int path_err = user_read_path(src_addr, src, sizeof(src));
    if (path_err < 0)
        return path_err;
    char dst[MAX_PATH];
    path_err = user_read_path(dst_addr, dst, sizeof(dst));
    if (path_err < 0)
        return path_err;
    STRACE("renameat(%d, \"%s\", %d, \"%s\")", src_at_f, src, dst_at_f, dst);
    struct fd *src_at FD_REF = at_fd(src_at_f, src);
    if (src_at == NULL)
        return _EBADF;
    struct fd *dst_at FD_REF = at_fd(dst_at_f, dst);
    if (dst_at == NULL)
        return _EBADF;
    return generic_renameat2(src_at, src, dst_at, dst, flags);
}

dword_t sys_renameat(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr) {
    return sys_renameat2(src_at_f, src_addr, dst_at_f, dst_addr, 0);
}

dword_t sys_rename(addr_t src_addr, addr_t dst_addr) {
    return sys_renameat2(AT_FDCWD_, src_addr, AT_FDCWD_, dst_addr, 0);
}

dword_t sys_symlinkat(addr_t target_addr, fd_t at_f, addr_t link_addr) {
    char target[MAX_PATH];
    int path_err = user_read_path(target_addr, target, sizeof(target));
    if (path_err < 0)
        return path_err;
    char link[MAX_PATH];
    path_err = user_read_path(link_addr, link, sizeof(link));
    if (path_err < 0)
        return path_err;
    STRACE("symlinkat(\"%s\", %d, \"%s\")", target, at_f, link);
    struct fd *at FD_REF = at_fd(at_f, link);
    if (at == NULL)
        return _EBADF;
    return generic_symlinkat(target, at, link);
}

dword_t sys_symlink(addr_t target_addr, addr_t link_addr) {
    return sys_symlinkat(target_addr, AT_FDCWD_, link_addr);
}

dword_t sys_mknodat(fd_t at_f, addr_t path_addr, mode_t_ mode, dev_t_ dev) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("mknodat(%d, \"%s\", %#x, %#x)", at_f, path, mode, dev);
    apply_umask(&mode);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    return generic_mknodat_excl(at, path, mode, dev);
}

dword_t sys_mknod(addr_t path_addr, mode_t_ mode, dev_t_ dev) {
    return sys_mknodat(AT_FDCWD_, path_addr, mode, dev);
}

// Opened by path, a file knows how: its flags are the open's. The others, such
// as pipes and sockets, tell by themselves.
int fd_rw_allowed(struct fd *fd, bool write) {
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (fd->mount == NULL || is_adhoc_fd(fd))
        return 0;
    int mode = fd->flags & O_ACCMODE_;
    return mode == O_RDWR_ || mode == (write ? O_WRONLY_ : O_RDONLY_) ? 0 : _EBADF;
}

// The error of a descriptor that has no such operation.
static int fd_no_rw(struct fd *fd) {
    return fd->ops->access == O_RDWR_ || (fd->mount != NULL && !is_adhoc_fd(fd)) ? _EINVAL : _EBADF;
}

static ssize_t fd_read_buf(struct fd *fd, void *buf, size_t size) {
    if (S_ISDIR(fd->type))
        return _EISDIR;

    ssize_t res;
    if (fd->ops->read) {
        res = fd->ops->read(fd, buf, size);
    } else if (fd->ops->pread) {
        lock(&fd->lock); // the position, and what /proc keeps with the file
        res = fd->ops->pread(fd, buf, size, fd->offset);
        if (res > 0) {
            fd->ops->lseek(fd, res, LSEEK_CUR);
        }
        unlock(&fd->lock);
    } else {
        return fd_no_rw(fd);
    }

    if (res >= 0) {
        size_t print_size = res;
        if (print_size > 100) print_size = 100;
        STRACE(" \"%.*s\"", print_size, buf);
    }
    if (res > 0 && fsnotify_active())
        fsnotify_fd_event(fd, IN_ACCESS_);
    return res;
}

// Linux's limits: at most UIO_MAXIOV elements, and one call transfers at
// most MAX_RW_COUNT bytes (a longer request is shortened, not refused).
#define UIO_MAXIOV_ 1024
#define MAX_RW_COUNT_ 0x7ffff000u

static ssize_t fd_write_buf(struct fd *fd, void *buf, size_t size) {
    ssize_t res;
    if (fd->ops->write) {
        res = fd->ops->write(fd, buf, size);
    } else if (fd->ops->pwrite) {
        lock(&fd->lock);
        res = fd->ops->pwrite(fd, buf, size, fd->offset);
        if (res > 0) {
            fd->ops->lseek(fd, res, LSEEK_CUR);
        }
        unlock(&fd->lock);
    } else {
        return fd_no_rw(fd);
    }
    if (res > 0 && fsnotify_active())
        fsnotify_fd_event(fd, IN_MODIFY_);
    return res;
}


struct iovec_ *read_iovec(addr_t iovec_addr, unsigned iovec_count) {
    if (iovec_count > UIO_MAXIOV_)
        return ERR_PTR(_EINVAL);
#ifdef GUEST_ARM64
    // ARM64 uses 64-bit iovec structure (16 bytes per entry)
    // We read the 64-bit version and convert to 32-bit for internal use
    size_t iovec64_size = sizeof(struct iovec64_) * iovec_count;
    struct iovec64_ *iovec64 = malloc(iovec64_size);
    if (iovec64 == NULL)
        return ERR_PTR(_ENOMEM);
    if (user_read(iovec_addr, iovec64, iovec64_size)) {
        free(iovec64);
        return ERR_PTR(_EFAULT);
    }

    // Convert to 32-bit iovec for internal processing
    struct iovec_ *iovec = malloc(sizeof(struct iovec_) * iovec_count);
    if (iovec == NULL) {
        free(iovec64);
        return ERR_PTR(_ENOMEM);
    }
    for (unsigned i = 0; i < iovec_count; i++) {
        // A length that is negative as ssize_t is EINVAL; others are bounded
        // by MAX_RW_COUNT rather than truncated to 32 bits.
        if ((int64_t) iovec64[i].len < 0) {
            free(iovec64);
            free(iovec);
            return ERR_PTR(_EINVAL);
        }
        iovec[i].base = (addr_t)iovec64[i].base;
        iovec[i].len = iovec64[i].len > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : (uint_t)iovec64[i].len;
    }
    free(iovec64);
    return iovec;
#else
    dword_t iovec_size = sizeof(struct iovec_) * iovec_count;
    struct iovec_ *iovec = malloc(iovec_size);
    if (iovec == NULL)
        return ERR_PTR(_ENOMEM);
    if (user_read(iovec_addr, iovec, iovec_size)) {
        free(iovec);
        return ERR_PTR(_EFAULT);
    }
    return iovec;
#endif
}

static ssize_t fd_pwrite_buf(struct fd *fd, char *buf, size_t size, off_t_ off) {
#ifdef __APPLE__
    if (realfs_appends(fd))
        return realfs_append(fd, buf, size);
#endif
    if (fd->ops->pwrite)
        return fd->ops->pwrite(fd, buf, size, off);
    if (!fd->ops->lseek || !fd->ops->write)
        return _ESPIPE;
    off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
    ssize_t res;
    if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) >= 0) {
        res = fd->ops->write(fd, buf, size);
        off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
        assert(lseek_res >= 0);
    }
    return res;
}

static ssize_t fd_pread_buf(struct fd *fd, char *buf, size_t size, off_t_ off) {
    if (fd->ops->pread)
        return fd->ops->pread(fd, buf, size, off);
    if (!fd->ops->lseek || !fd->ops->read)
        return _ESPIPE;
    off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
    ssize_t res;
    if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) >= 0) {
        res = fd->ops->read(fd, buf, size);
        off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
        assert(lseek_res >= 0);
    }
    return res;
}

// --- Reads and writes through a bounded host buffer ---
//
// Linux copies straight between the file and the guest's pages; here the
// bytes pass through a host buffer, which is never larger than RW_CHUNK_, so
// a huge count costs no more host memory than a small one. Before each chunk
// the guest range is checked: the chunk stops at the first page the guest
// cannot access, and a call that reached such a page returns the bytes done
// so far, or EFAULT when there are none, as Linux does.
#define RW_CHUNK_ (1u << 20)

// Where the next byte of a guest vector goes.
struct iov_cursor {
    struct iovec_ *iov;
    unsigned count, i;
    size_t in;
};

// The bytes from the cursor on, at most max, that the guest can write (for
// a read) or read (for a write) without a fault.
static size_t iov_accessible(struct iov_cursor c, size_t max, bool guest_writes) {
    size_t total = 0;
    while (total < max && c.i < c.count) {
        size_t len = c.iov[c.i].len - c.in;
        if (len > max - total)
            len = max - total;
        size_t ok = len == 0 ? 0 : user_accessible(c.iov[c.i].base + c.in, len, guest_writes);
        total += ok;
        if (ok < len)
            break;
        c.i++;
        c.in = 0;
    }
    return total;
}

// Copies n bytes between buf and the guest at the cursor and moves it on.
// Returns how many there were before a page that cannot be accessed after all
// (one past the end of a mapped file).
static size_t iov_copy(struct iov_cursor *c, char *buf, size_t n, bool to_guest) {
    size_t done = 0;
    bool by_page = false;
    while (done < n && c->i < c->count) {
        size_t len = c->iov[c->i].len - c->in;
        if (len > n - done)
            len = n - done;
        addr_t addr = c->iov[c->i].base + c->in;
        size_t in_page = PAGE_SIZE - PGOFFSET(addr);
        if (by_page && len > in_page)
            len = in_page;
        if (len > 0 && (to_guest ? user_write(addr, buf + done, len) : user_read(addr, buf + done, len))) {
            if (by_page || len <= in_page)
                break;
            by_page = true;
            continue;
        }
        done += len;
        c->in += len;
        if (c->in == c->iov[c->i].len) {
            c->i++;
            c->in = 0;
        }
    }
    return done;
}

// What a read into a buffer that is not there gives, where Linux does not
// come to look at the buffer: nothing at the end of a file, EAGAIN from an
// empty pipe or socket that does not wait. EFAULT otherwise.
static ssize_t read_nowhere(struct fd *fd, bool positional, off_t_ off) {
    if (S_ISREG(fd->type) && (fd->ops->pread != NULL || positional)) {
        char byte;
        lock(&fd->lock);
        if (!positional && fd->ops->lseek != NULL)
            off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        ssize_t res = off < 0 ? off : fd_pread_buf(fd, &byte, 1, off);
        unlock(&fd->lock);
        return res > 0 ? _EFAULT : res;
    }
    if (!positional && fd->ops->poll != NULL && (fd_getflags(fd) & O_NONBLOCK_) &&
            !(fd->ops->poll(fd) & (POLL_READ | POLL_ERR | POLL_HUP)))
        return _EAGAIN;
    return _EFAULT;
}

// A file or a memory device hands over all it is asked for, so a read goes
// on chunk after chunk; a pipe, socket or terminal hands over what it has,
// and a second chunk could wait where Linux returns.
static bool read_repeats(struct fd *fd) {
    return S_ISREG(fd->type) || S_ISBLK(fd->type) || (S_ISCHR(fd->type) && mem_fd_lacks_poll(fd));
}

// A message socket's write is one message: no chunks, at most this many
// bytes (both hosts refuse datagrams far smaller with EMSGSIZE).
#define RW_MESSAGE_MAX_ (256u << 10)
// One append is one host write, as on Linux, up to this many bytes; past
// it an append goes in chunks that another appender may come between.
#define RW_APPEND_CHUNK_ (16u << 20)

// Bytes a write of size at pos may put in a regular file under
// RLIMIT_FSIZE; past the limit SIGXFSZ is sent and the write is EFBIG.
static ssize_t fsize_allowed(off_t_ pos, size_t size) {
    rlim_t_ limit = rlimit(RLIMIT_FSIZE_);
    if (limit == RLIM_INFINITY_ || size == 0 || pos < 0)
        return size;
    if ((qword_t) pos >= limit) {
        send_signal(current, SIGXFSZ_, SIGINFO_NIL);
        return _EFBIG;
    }
    return size > limit - pos ? limit - pos : size;
}

static ssize_t fsize_check(struct fd *fd, size_t size, bool positional, off_t_ off) {
    if (rlimit(RLIMIT_FSIZE_) == RLIM_INFINITY_ || !S_ISREG(fd->type))
        return size;
    if (fd->flags & O_APPEND_) {
        struct statbuf stat = {};
        if (fd->mount->fs->fstat(fd, &stat) < 0)
            return size;
        off = stat.size;
    } else if (!positional) {
        if (fd->ops->lseek == NULL)
            return size;
        lock(&fd->lock);
        off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        unlock(&fd->lock);
    }
    return fsize_allowed(off, size);
}

static ssize_t rw_call_plain(struct fd *fd, char *buf, size_t size, bool write, bool positional, off_t_ off) {
    if (write) {
        ssize_t allowed = fsize_check(fd, size, positional, off);
        if (allowed < 0)
            return allowed;
        size = allowed;
    }
    if (!positional)
        return write ? fd_write_buf(fd, buf, size) : fd_read_buf(fd, buf, size);
    lock(&fd->lock);
    ssize_t res = write ? fd_pwrite_buf(fd, buf, size, off) : fd_pread_buf(fd, buf, size, off);
    unlock(&fd->lock);
    return res;
}

ssize_t rw_call(struct fd *fd, char *buf, size_t size, bool write, bool positional, off_t_ off) {
    int err = fd_rw_allowed(fd, write);
    if (err < 0)
        return err;
    if (write && size > 0)
        fd_priv_written(fd);
    ssize_t res = rw_call_plain(fd, buf, size, write, positional, off);
    if (write && res > 0)
        fd_priv_written(fd);
    return res;
}

// read, readv, pread, preadv and their writing counterparts.
static ssize_t fd_rw_vector(struct fd *fd, struct iovec_ *iov, unsigned count, bool write,
                            bool positional, off_t_ off) {
    if (positional && !(fd->flags & O_PATH_) && S_ISFIFO(fd->type))
        return _ESPIPE;
    int err = fd_rw_allowed(fd, write);
    if (err < 0)
        return err;
    size_t total = 0;
    for (unsigned i = 0; i < count && total < MAX_RW_COUNT_; i++)
        total += iov[i].len;
    if (total > MAX_RW_COUNT_)
        total = MAX_RW_COUNT_;
    // fd->type is 0 for sockets (they are not opened by path).
    bool one = write && sock_is_message_socket(fd);
    if (one && total > RW_MESSAGE_MAX_)
        return _EMSGSIZE;
    size_t limit = write && !positional && (fd->flags & O_APPEND_) && S_ISREG(fd->type) ? RW_APPEND_CHUNK_ : RW_CHUNK_;
    // No more than its size comes out of a pipe at once: the rest of a large
    // buffer need not be looked at for each of many small pieces.
    if (!write && total > PAGE_SIZE && fd_pipe(fd) != NULL)
        limit = (size_t) pipe_get_capacity(fd_pipe(fd));
    size_t chunk = total < limit || one ? total : limit;
    char *buf = malloc(chunk ? chunk : 1);
    if (buf == NULL)
        return _ENOMEM;
    struct iov_cursor c = {iov, count, 0, 0};
    bool repeats = write ? !one : read_repeats(fd);
    size_t done = 0;
    ssize_t res = 0;
    do {
        size_t want = total - done < chunk ? total - done : chunk;
        size_t ok = iov_accessible(c, want, !write);
        // A message is sent whole or not at all (Linux: EFAULT, nothing sent).
        if (one && ok < want) {
            res = _EFAULT;
            break;
        }
        if (ok == 0 && want > 0) {
            // A descriptor error comes before the fault, as on Linux.
            res = done > 0 ? 0 : rw_call(fd, buf, 0, write, positional, off);
            if (res >= 0)
                res = write || done > 0 ? _EFAULT : read_nowhere(fd, positional, off);
            break;
        }
        if (write && ok > 0) {
            ok = iov_copy(&c, buf, ok, false);
            if (ok == 0 || (one && ok < want)) {
                res = _EFAULT;
                break;
            }
        }
        ssize_t r = rw_call(fd, buf, ok, write, positional, off + (off_t_) done);
        if (r < 0) {
            res = r;
            break;
        }
        if ((size_t) r > ok)
            r = (ssize_t) ok;
        if (!write && r > 0) {
            size_t taken = iov_copy(&c, buf, (size_t) r, true);
            if (taken < (size_t) r) {
                // The position moves by what was handed over.
                if (!positional && S_ISREG(fd->type) && fd->ops->lseek != NULL) {
                    lock(&fd->lock);
                    fd->ops->lseek(fd, (off_t_) taken - r, LSEEK_CUR);
                    unlock(&fd->lock);
                }
                done += taken;
                res = _EFAULT;
                break;
            }
        }
        done += (size_t) r;
        if ((size_t) r < ok || ok < want || !repeats)
            break;
        // Two gigabytes take a while. As on Linux only a signal that ends
        // the process cuts a file's short, and any signal the others'.
        if (S_ISREG(fd->type) ? signal_fatal_pending() : realfs_should_surface_eintr())
            break;
    } while (done < total);
    free(buf);
    if (done > 0 && positional && fsnotify_active())
        fsnotify_fd_event(fd, write ? IN_MODIFY_ : IN_ACCESS_);
    return done > 0 ? (ssize_t) done : res;
}

// The calls hold a reference to the open file throughout, as Linux does:
// another thread may close the descriptor while this one is blocked in it.
static ssize_t rw_vector(fd_t fd_no, struct iovec_ *iov, unsigned count, bool write,
                         bool positional, off_t_ off) {
    if (positional && off < 0)
        return _EINVAL;
    struct fd *fd = f_get_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    ssize_t res = fd_rw_vector(fd, iov, count, write, positional, off);
    fd_close(fd);
    return res;
}

static ssize_t rw_guest_vector(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count, bool write,
                               bool positional, off_t_ off) {
    if (positional && off < 0)
        return _EINVAL;
    struct iovec_ *iovec = read_iovec(iovec_addr, iovec_count);
    if (IS_ERR(iovec))
        return PTR_ERR(iovec);
    ssize_t res = rw_vector(fd_no, iovec, iovec_count, write, positional, off);
    free(iovec);
    return res;
}

dword_t sys_read(fd_t fd_no, addr_t buf_addr, dword_t size) {
    STRACE("read(%d, 0x%x, %d)", fd_no, buf_addr, size);
    struct iovec_ iov = {.base = buf_addr, .len = size > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : size};
    return rw_vector(fd_no, &iov, 1, false, false, 0);
}

dword_t sys_write(fd_t fd_no, addr_t buf_addr, dword_t size) {
    STRACE("write(%d, 0x%x, %d)", fd_no, buf_addr, size);
    struct iovec_ iov = {.base = buf_addr, .len = size > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : size};
    return rw_vector(fd_no, &iov, 1, true, false, 0);
}

dword_t sys_readv(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count) {
    STRACE("readv(%d, %#x, %d)", fd_no, iovec_addr, iovec_count);
    return rw_guest_vector(fd_no, iovec_addr, iovec_count, false, false, 0);
}

dword_t sys_writev(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count) {
    STRACE("writev(%d, %#x, %d)", fd_no, iovec_addr, iovec_count);
    return rw_guest_vector(fd_no, iovec_addr, iovec_count, true, false, 0);
}

dword_t sys_pread(fd_t f, addr_t buf_addr, dword_t size, off_t_ off) {
    STRACE("pread(%d, 0x%x, %d, %d)", f, buf_addr, size, off);
    struct iovec_ iov = {.base = buf_addr, .len = size > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : size};
    return rw_vector(f, &iov, 1, false, true, off);
}

dword_t sys_pwrite(fd_t f, addr_t buf_addr, dword_t size, off_t_ off) {
    STRACE("pwrite(%d, 0x%x, %d, %d)", f, buf_addr, size, off);
    struct iovec_ iov = {.base = buf_addr, .len = size > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : size};
    return rw_vector(f, &iov, 1, true, true, off);
}

dword_t sys_preadv(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count, off_t_ off) {
    STRACE("preadv(%d, %#x, %d, %lld)", fd_no, iovec_addr, iovec_count, (long long)off);
    return rw_guest_vector(fd_no, iovec_addr, iovec_count, false, true, off);
}

dword_t sys_pwritev(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count, off_t_ off) {
    STRACE("pwritev(%d, %#x, %d, %lld)", fd_no, iovec_addr, iovec_count, (long long)off);
    return rw_guest_vector(fd_no, iovec_addr, iovec_count, true, true, off);
}

dword_t sys__llseek(fd_t f, dword_t off_high, dword_t off_low, addr_t res_addr, dword_t whence) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (!fd->ops->lseek)
        return fd->ops->stays ? 0 : _ESPIPE;
    lock(&fd->lock);
    off_t_ off = ((qword_t) off_high << 32) | off_low;
    STRACE("llseek(%d, %lu, %#x, %d)", f, off, res_addr, whence);
    off_t_ res = fd->ops->lseek(fd, off, whence);
    STRACE(" -> %lu", res);
    unlock(&fd->lock);
    if (res < 0)
        return res;
    if (user_put(res_addr, res))
        return _EFAULT;
    return 0;
}

dword_t sys_lseek(fd_t f, dword_t off, dword_t whence) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (!fd->ops->lseek)
        return fd->ops->stays ? 0 : _ESPIPE;
    lock(&fd->lock);
    off_t res = fd->ops->lseek(fd, off, whence);
    unlock(&fd->lock);
    if ((dword_t) res != res)
        return _EOVERFLOW;
    return res;
}

// 64-bit lseek for ARM64
// Returns the new file position directly (not via pointer like _llseek)
qword_t sys_lseek64(fd_t f, sqword_t off, dword_t whence) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (!fd->ops->lseek)
        return fd->ops->stays ? 0 : _ESPIPE;
    lock(&fd->lock);
    STRACE("lseek64(%d, %lld, %d)", f, (long long)off, whence);
    off_t_ res = fd->ops->lseek(fd, off, whence);
    STRACE(" -> %lld", (long long)res);
    unlock(&fd->lock);
    return res;
}

// The flags of preadv2 and pwritev2 that are understood. RWF_HIPRI asks for
// nothing that can be seen.
#define RWF_HIPRI_ 1
#define RWF_DSYNC_ 2
#define RWF_SYNC_ 4
#define RWF_KNOWN_ (RWF_HIPRI_ | RWF_DSYNC_ | RWF_SYNC_)

dword_t sys_pwritev2(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count, off_t_ off, dword_t off_high, dword_t flags) {
    // The kernel ABI is (fd, iov, count, pos_l, pos_h, flags); on a 64-bit
    // guest pos_l is the whole offset and pos_h is ignored. Reading flags from
    // the pos_h slot rejected libc's pwritev2(..., -1, 0) (pos_h = -1).
    (void) off_high;
    STRACE("pwritev2(%d, %#x, %d, %lld, %#x)", fd_no, iovec_addr, iovec_count, (long long)off, flags);
    if (flags & ~RWF_KNOWN_)
        return _EOPNOTSUPP;
    // Offset -1 means the current file position, as writev (Bun writes pipes
    // and stdout this way; positional writes there failed with EINVAL).
    sdword_t written = off == -1 ? sys_writev(fd_no, iovec_addr, iovec_count) :
        sys_pwritev(fd_no, iovec_addr, iovec_count, off);
    if (written > 0 && (flags & (RWF_DSYNC_ | RWF_SYNC_))) {
        // Pipes and the like have nothing to write out.
        int err = sys_fsync(fd_no);
        if (err < 0 && err != _EINVAL)
            return err;
    }
    return written;
}

dword_t sys_preadv2(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count, off_t_ off, dword_t off_high, dword_t flags) {
    (void) off_high; // see sys_pwritev2
    STRACE("preadv2(%d, %#x, %d, %lld, %#x)", fd_no, iovec_addr, iovec_count, (long long)off, flags);
    if (flags & ~RWF_KNOWN_)
        return _EOPNOTSUPP;
    // Offset -1 means the current file position, as readv.
    if (off == -1)
        return sys_readv(fd_no, iovec_addr, iovec_count);
    return sys_preadv(fd_no, iovec_addr, iovec_count, off);
}

static ssize_t process_vm_copy(pid_t_ pid, addr_t local_iov_addr, dword_t local_iovcnt,
                               addr_t remote_iov_addr, dword_t remote_iovcnt,
                               dword_t flags, bool write_remote) {
    if (flags != 0)
        return _EINVAL;
    struct iovec_ *local = read_iovec(local_iov_addr, local_iovcnt);
    if (IS_ERR(local))
        return PTR_ERR(local);
    struct iovec_ *remote = read_iovec(remote_iov_addr, remote_iovcnt);
    if (IS_ERR(remote)) {
        free(local);
        return PTR_ERR(remote);
    }

    // A process that raised its ids (a set-user-ID program started by this
    // user) is not this user's to read or change. The whole copy goes to the
    // address space checked here: the process may run another program, raise
    // its ids or end before the copy is done.
    struct mm *mm = NULL;
    int err = 0;
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    if (task == NULL) {
        err = _ESRCH;
    } else if (!task_may_access(task)) {
        err = _EPERM;
    } else {
        lock(&task->general_lock);
        if (task->mm != NULL && task->mem != NULL) {
            mm = task->mm;
            mm_retain(mm);
        } else {
            err = _ESRCH;
        }
        unlock(&task->general_lock);
    }
    unlock(&pids_lock);
    if (err < 0) {
        free(local);
        free(remote);
        return err;
    }

    char buf[4096];
    size_t li = 0, ri = 0, lo = 0, ro = 0;
    ssize_t done = 0;
    while (li < local_iovcnt && ri < remote_iovcnt) {
        size_t lrem = local[li].len - lo;
        size_t rrem = remote[ri].len - ro;
        size_t chunk = lrem < rrem ? lrem : rrem;
        if (chunk > sizeof(buf))
            chunk = sizeof(buf);
        if (chunk == 0) {
            if (lrem == 0) { li++; lo = 0; }
            if (rrem == 0) { ri++; ro = 0; }
            continue;
        }
        if (write_remote) {
            if (user_read(local[li].base + lo, buf, chunk))
                break;
            if (user_write_mm_mem(&mm->mem, remote[ri].base + ro, buf, chunk))
                break;
        } else {
            if (user_read_mm_mem(&mm->mem, remote[ri].base + ro, buf, chunk))
                break;
            if (user_write(local[li].base + lo, buf, chunk))
                break;
        }
        done += chunk;
        lo += chunk;
        ro += chunk;
        if (lo == local[li].len) { li++; lo = 0; }
        if (ro == remote[ri].len) { ri++; ro = 0; }
    }

    mm_release(mm);
    free(local);
    free(remote);
    return done > 0 ? done : _EFAULT;
}

ssize_t sys_process_vm_readv(pid_t_ pid, addr_t local_iov_addr, dword_t local_iovcnt,
                             addr_t remote_iov_addr, dword_t remote_iovcnt, dword_t flags) {
    STRACE("process_vm_readv(%d, %#x, %d, %#x, %d, %#x)", pid, local_iov_addr, local_iovcnt, remote_iov_addr, remote_iovcnt, flags);
    return process_vm_copy(pid, local_iov_addr, local_iovcnt, remote_iov_addr, remote_iovcnt, flags, false);
}

ssize_t sys_process_vm_writev(pid_t_ pid, addr_t local_iov_addr, dword_t local_iovcnt,
                              addr_t remote_iov_addr, dword_t remote_iovcnt, dword_t flags) {
    STRACE("process_vm_writev(%d, %#x, %d, %#x, %d, %#x)", pid, local_iov_addr, local_iovcnt, remote_iov_addr, remote_iovcnt, flags);
    return process_vm_copy(pid, local_iov_addr, local_iovcnt, remote_iov_addr, remote_iovcnt, flags, true);
}

static int fd_ioctl(struct fd *fd, dword_t cmd, addr_t arg) {
    ssize_t size = -1;
    if (fd->ops->ioctl_size)
        size = fd->ops->ioctl_size(cmd);
    if (size < 0)
        return _ENOTTY;
    if (size == 0)
        return fd->ops->ioctl(fd, cmd, (void *) (long) arg);

    // praying that this won't break
    char buf[size];
    if (user_read(arg, buf, size))
        return _EFAULT;
    int res = fd->ops->ioctl(fd, cmd, buf);
    if (res < 0)
        return res;
    if (user_write(arg, buf, size))
        return _EFAULT;
    return res;
}

static int set_nonblock(struct fd *fd, addr_t nb_addr) {
    dword_t nonblock;
    if (user_get(nb_addr, nonblock))
        return _EFAULT;
    int flags = fd_getflags(fd);
    if (nonblock)
        flags |= O_NONBLOCK_;
    else
        flags &= ~O_NONBLOCK_;
    return fd_setflags(fd, flags);
}

// The files whose Linux driver has an fasync operation, among those this
// kernel has: sockets, pipes and FIFOs, terminals, inotify and /dev/fuse.
bool fd_takes_async(struct fd *fd) {
    if (fd->ops == &socket_fdops || fd->ops == &tty_dev.fd || inotify_group(fd) != NULL || fuse_dev_is(fd))
        return true;
    if (S_ISFIFO(fd->type))
        return true;
    // The app's standard input or output: no path, the type only in the stat.
    return fd->type == 0 && fd->ops == &realfs_fdops && S_ISFIFO(fd->stat.mode);
}

// FIOASYNC turns O_ASYNC on or off. Linux accepts it on a file whose driver
// has an fasync operation and fails it with ENOTTY on others when it would
// change the flag.
static int set_async(struct fd *fd, fd_t f, addr_t on_addr) {
    dword_t on;
    if (user_get(on_addr, on))
        return _EFAULT;
    if (!fd_takes_async(fd))
        return on ? _ENOTTY : 0;
    return fd_async_set(fd, f, on != 0);
}

// The socket ioctls that do what F_SETOWN and F_GETOWN do.
#define FIOSETOWN_ 0x8901
#define SIOCSPGRP_ 0x8902
#define FIOGETOWN_ 0x8903
#define SIOCGPGRP_ 0x8904

static int socket_owner_ioctl(struct fd *fd, dword_t cmd, addr_t arg) {
    sdword_t who = 0;
    if (cmd == FIOGETOWN_ || cmd == SIOCGPGRP_) {
        who = fd_owner_get(fd).id;
        return user_put(arg, who) ? _EFAULT : 0;
    }
    if (user_get(arg, who))
        return _EFAULT;
    return who == INT_MIN ? _EINVAL : fd_owner_set(fd, who, false, true);
}

dword_t sys_ioctl(fd_t f, dword_t cmd, addr_t arg) {
    STRACE("ioctl(%d, 0x%x, 0x%llx)", f, cmd, (unsigned long long)arg);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;

    switch (cmd) {
        case FIONBIO_:
            return set_nonblock(fd, arg);
        case FIOASYNC_:
            return set_async(fd, f, arg);
        case FIOSETOWN_:
        case SIOCSPGRP_:
        case FIOGETOWN_:
        case SIOCGPGRP_:
            if (fd->ops == &socket_fdops)
                return socket_owner_ioctl(fd, cmd, arg);
            break;
        // Under the table lock: growing the table frees the old cloexec bits.
        case FIOCLEX_:
            lock(&current->files->lock);
            bit_set(f, current->files->cloexec);
            unlock(&current->files->lock);
            return 0;
        case FIONCLEX_:
            lock(&current->files->lock);
            bit_clear(f, current->files->cloexec);
            unlock(&current->files->lock);
            return 0;
    }
    return fd_ioctl(fd, cmd, arg);
}

dword_t sys_getcwd(addr_t buf_addr, dword_t size) {
    STRACE("getcwd(%#x, %#x)", buf_addr, size);
    lock(&current->fs->lock);
    struct fd *wd = fd_retain(current->fs->pwd);
    unlock(&current->fs->lock);
    // Inside a chroot, from its root; a directory outside it is shown, as
    // Linux does, as "(unreachable)" before its full path.
    char pwd[MAX_PATH + 1 + sizeof("(unreachable)")];
    bool outside;
    int err = generic_getpath_seen(wd, pwd, &outside);
    fd_close(wd);
    if (err < 0)
        return err;
    if (outside) {
        memmove(pwd + strlen("(unreachable)"), pwd, strlen(pwd) + 1);
        memcpy(pwd, "(unreachable)", strlen("(unreachable)"));
    }

    if (strlen(pwd) + 1 > size)
        return _ERANGE;
    size = strlen(pwd) + 1;
    char *buf = malloc(size);
    if (buf == NULL)
        return _ENOMEM;
    strcpy(buf, pwd);
    STRACE(" \"%.*s\"", size, buf);
    dword_t res = size;
    if (user_write(buf_addr, buf, size))
        res = _EFAULT;
    free(buf);
    return res;
}

static struct fd *open_dir(const char *path) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, true);
    if (err < 0)
        return ERR_PTR(err);
    if (!S_ISDIR(stat.mode))
        return ERR_PTR(_ENOTDIR);
    // Search permission is what it takes, not leave to list it.
    err = access_check(&stat, AC_X);
    if (err < 0)
        return ERR_PTR(err);
    return generic_open(path, O_PATH_ | O_DIRECTORY_, 0);
}

// The old directory is released after fs->lock: its last close can run
// file-system code that takes other locks.
void fs_chdir(struct fs_info *fs, struct fd *fd) {
    lock(&fs->lock);
    struct fd *old = fs->pwd;
    fs->pwd = fd;
    unlock(&fs->lock);
    if (old != NULL)
        fd_close(old);
}

dword_t sys_chdir(addr_t path_addr) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("chdir(\"%s\")", path);

    struct fd *dir = open_dir(path);
    if (IS_ERR(dir))
        return PTR_ERR(dir);
    fs_chdir(current->fs, dir);
    return 0;
}

dword_t sys_fchdir(fd_t f) {
    STRACE("fchdir(%d)", f);
    // The reference taken under the table lock becomes the working
    // directory's: a close in another thread cannot free it first.
    struct fd *dir = f_get_retained(f);
    if (dir == NULL)
        return _EBADF;
    int err = S_ISDIR(dir->type) ? fd_access(dir, AC_X) : _ENOTDIR;
    if (err < 0) {
        fd_close(dir);
        return err;
    }
    fs_chdir(current->fs, dir);
    return 0;
}

dword_t sys_chroot(addr_t path_addr) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("chroot(\"%s\")", path);
    // Root only, as on Linux: a chroot changes what absolute paths name for
    // set-user-ID programs and the administrator command.
    struct fd *dir = open_dir(path);
    if (IS_ERR(dir))
        return PTR_ERR(dir);
    if (!superuser()) {
        fd_close(dir);
        return _EPERM;
    }
    lock(&current->fs->lock);
    struct fd *old = current->fs->root;
    current->fs->root = dir;
    unlock(&current->fs->lock);
    if (old != NULL)
        fd_close(old); // after the lock, as in fs_chdir
    return 0;
}

dword_t sys_umask(dword_t mask) {
    STRACE("umask(0%o)", mask);
    struct fs_info *fs = current->fs;
    lock(&fs->lock);
    mode_t_ old_umask = fs->umask;
    fs->umask = ((mode_t_) mask) & 0777;
    unlock(&fs->lock);
    return old_umask;
}

#define ST_VALID_ 0x20

// at: the mount asked about, which may be a bind mount.
static int mount_statfs(struct mount *at, struct statfsbuf *stat) {
    static const struct { int ms; int st; } flags[] = {
        {MS_READONLY_, 1}, {MS_NOSUID_, 2}, {MS_NODEV_, 4}, {MS_NOEXEC_, 8}, {MS_NOATIME_, 0x400},
        {MS_NODIRATIME_, 0x800}, {MS_RELATIME_, 0x1000}, {MS_NOSYMFOLLOW_, 0x2000},
    };
    struct mount *mount = at->origin != NULL ? at->origin : at;
    int err = 0;
    if (mount->fs->statfs)
        err = mount->fs->statfs(mount, stat);
    if (stat->type == 0)
        stat->type = mount->fs->magic;
    stat->flags |= ST_VALID_;
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if ((at->flags & flags[i].ms) || (flags[i].ms == MS_READONLY_ && mount->sb_readonly))
            stat->flags |= flags[i].st;
    }
    return err;
}

static int_t statfs_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = buf.fsid,
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

static int_t statfs64_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs64_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = buf.fsid,
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

dword_t sys_statfs(addr_t path_addr, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    int path_err = user_read_path(path_addr, path_raw, sizeof(path_raw));
    if (path_err < 0)
        return path_err;
    STRACE("statfs(\"%s\", %#x)", path_raw, buf_addr);
    char path[MAX_PATH];
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path_raw, &stat, true);
    if (err < 0)
        return err;
    err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_statfs64(addr_t path_addr, dword_t buf_size, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    int path_err = user_read_path(path_addr, path_raw, sizeof(path_raw));
    if (path_err < 0)
        return path_err;
    STRACE("statfs64(\"%s\", %d, %#x)", path_raw, buf_size, buf_addr);
    if (buf_size != sizeof(struct statfs64_))
        return _EINVAL;
    char path[MAX_PATH];
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path_raw, &stat, true);
    if (err < 0)
        return err;
    err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs64_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_fstatfs(fd_t f, addr_t buf_addr) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs_mount(fd_mount(fd), buf_addr);
}

dword_t sys_fstatfs64(fd_t f, addr_t buf_addr) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs64_mount(fd_mount(fd), buf_addr);
}

#if defined(GUEST_ARM64)
// ARM64 uses statfs (not statfs64) with a different structure layout
// The structure uses 64-bit fields throughout (LP64 ABI)
static int_t statfs_arm64_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs_arm64_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = {buf.fsid & 0xFFFFFFFF, buf.fsid >> 32},
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

dword_t sys_statfs_arm64(addr_t path_addr, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    int path_err = user_read_path(path_addr, path_raw, sizeof(path_raw));
    if (path_err < 0)
        return path_err;
    STRACE("statfs(\"%s\", %#llx)", path_raw, (unsigned long long)buf_addr);
    char path[MAX_PATH];
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path_raw, &stat, true);
    if (err < 0)
        return err;
    err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs_arm64_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_fstatfs_arm64(fd_t f, addr_t buf_addr) {
    STRACE("fstatfs(%d, %#llx)", f, (unsigned long long)buf_addr);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs_arm64_mount(fd_mount(fd), buf_addr);
}
#endif

dword_t sys_flock(fd_t f, dword_t operation) {
    dword_t want = operation & ~LOCK_NB_;
    if (want != LOCK_SH_ && want != LOCK_EX_ && want != LOCK_UN_)
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    STRACE("flock(%d, %#x)", f, operation);
    // O_PATH names a file without opening it: Linux refuses it.
    if (fd->flags & O_PATH_)
        return _EBADF;
    // A device node is the device, not the file holding its node; pipes,
    // sockets, /proc files and the like have no flock of their own.
    if (fd->mount == NULL || fd->mount->fs->flock == NULL || S_ISCHR(fd->type) || S_ISBLK(fd->type) ||
            S_ISFIFO(fd->type))
        return flock_emulated(fd, operation);
    return fd->mount->fs->flock(fd, operation);
}

#define UTIME_NOW_ ((1l << 30) - 1l)
#define UTIME_OMIT_ ((1l << 30) - 2l)

// Whether what a path names is on a mount that may be changed.
static bool path_writable(struct fd *at, const char *path_raw, bool follow_links) {
    char path[MAX_PATH];
    if (path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW) < 0)
        return true; // the call finds that error itself
    struct mount *mount = mount_find(path);
    bool writable = mount_writable(mount);
    mount_release(mount);
    return writable;
}

static dword_t sys_utime_common(fd_t at_f, addr_t path_addr, struct timespec atime, struct timespec mtime,
        dword_t flags, bool now) {
    if (atime.tv_nsec == UTIME_OMIT_ && mtime.tv_nsec == UTIME_OMIT_)
        return 0;
    char path[MAX_PATH] = "";
    if (path_addr != 0) {
        int path_err = user_read_path(path_addr, path, sizeof(path));
        if (path_err < 0)
            return path_err;
    } else if (at_f == AT_FDCWD_) {
        return _EFAULT;
    } else if (flags != 0) {
        return _EINVAL;
    }
    // Without a name (futimens), the times of the open file itself.
    bool by_fd = path_addr == 0 || (path[0] == '\0' && (flags & AT_EMPTY_PATH_) && at_f != AT_FDCWD_);
    STRACE("utimensat(%d, %s, {{%lld, %lld}, {%lld, %lld}}, %d)", at_f, path,
            (long long)atime.tv_sec, (long long)atime.tv_nsec,
            (long long)mtime.tv_sec, (long long)mtime.tv_nsec, flags);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;

    if (path_addr == 0 && (at->flags & O_PATH_))
        return _EBADF;

    bool follow_links = flags & AT_SYMLINK_NOFOLLOW_ ? false : true;
    const char *target = path[0] == '\0' && (flags & AT_EMPTY_PATH_) ? "." : path;
    // As on Linux: the owner (or root) may set any times; anyone with write
    // permission may set both to the current time.
    now = now || (atime.tv_nsec == UTIME_NOW_ && mtime.tv_nsec == UTIME_NOW_);
    if (now)
        atime.tv_nsec = mtime.tv_nsec = UTIME_NOW_;
    if (!fs_superuser()) {
        struct statbuf stat;
        int err = by_fd ? at->mount->fs->fstat(at, &stat) : generic_statat(at, target, &stat, follow_links);
        if (err < 0)
            return err;
        if (current->fsuid != stat.uid) {
            err = !now ? _EPERM : access_check(&stat, AC_W) < 0 ? _EACCES : 0;
            if (err < 0)
                return (by_fd ? mount_writable(fd_mount(at)) : path_writable(at, target, follow_links)) ? err : _EROFS;
        }
    }
    if (by_fd)
        return generic_futime(at, atime, mtime);
    return generic_utime(at, target, atime, mtime, follow_links);
}

dword_t sys_utimensat(fd_t at_f, addr_t path_addr, addr_t times_addr, dword_t flags) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = timespec_now(CLOCK_REALTIME);
    } else {
        struct timespec_ times[2];
        if (user_get(times_addr, times))
            return _EFAULT;
        for (int i = 0; i < 2; i++) {
            if ((uint64_t) times[i].nsec >= 1000000000 && times[i].nsec != UTIME_NOW_ && times[i].nsec != UTIME_OMIT_)
                return _EINVAL;
        }
        atime = convert_timespec(times[0]);
        mtime = convert_timespec(times[1]);
    }
    return sys_utime_common(at_f, path_addr, atime, mtime, flags, times_addr == 0);
}

dword_t sys_utimes(addr_t path_addr, addr_t times_addr) {
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = timespec_now(CLOCK_REALTIME);
    } else {
        struct timeval_ times[2];
        if (user_get(times_addr, times))
            return _EFAULT;
        if ((uint64_t) times[0].usec >= 1000000 || (uint64_t) times[1].usec >= 1000000)
            return _EINVAL;
        atime = convert_timeval(times[0]);
        mtime = convert_timeval(times[1]);
    }
    return sys_utime_common(AT_FDCWD_, path_addr, atime, mtime, 0, times_addr == 0);
}

dword_t sys_utime(addr_t path_addr, addr_t times_addr) {
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = timespec_now(CLOCK_REALTIME);
    } else {
        struct utimbuf_ {
            time_t_ actime;
            time_t_ modtime;
        } times;
        if (user_get(times_addr, times))
            return _EFAULT;
        atime.tv_sec = times.actime;
        atime.tv_nsec = 0;
        mtime.tv_sec = times.modtime;
        mtime.tv_nsec = 0;
    }
    return sys_utime_common(AT_FDCWD_, path_addr, atime, mtime, 0, times_addr == 0);
}

static int generic_fsetattr(struct fd *fd, struct attr attr) {
    if (fd->mount == NULL || fd->mount->fs->fsetattr == NULL)
        return _EPERM;
    // Linux's permission rules, as in generic_setattrat; a size needs a
    // descriptor open for writing, checked by the callers.
    struct statbuf existing;
    bool have = fd->mount->fs->fstat != NULL && fd->mount->fs->fstat(fd, &existing) == 0;
    int err = mount_write_begin(fd_mount(fd));
    if (err < 0)
        return err;
    if (have && attr.type != attr_size) {
        int denied = setattr_check(existing.uid, existing.gid, &attr);
        if (denied < 0) {
            mount_write_end(fd_mount(fd));
            return denied;
        }
    }
    if (attr.type == attr_size)
        fd_priv_written(fd);
    err = fd->mount->fs->fsetattr(fd, attr);
    if (err >= 0 && attr.type == attr_size)
        fd_priv_written(fd);
    else if (err >= 0)
        fs_priv_changed(&attr);
    if (err >= 0 && fsnotify_active())
        fsnotify_fd_event(fd, attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_);
    mount_write_end(fd_mount(fd));
    return err;
}

dword_t sys_fchmod(fd_t f, dword_t mode) {
    STRACE("fchmod(%d, %o)", f, mode);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    mode &= ~S_IFMT;
    return generic_fsetattr(fd, make_attr(mode, mode));
}

static dword_t do_fchmodat(fd_t at_f, addr_t path_addr, dword_t mode, dword_t flags) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("fchmodat(%d, \"%s\", %o, %#x)", at_f, path, mode, flags);
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    mode &= ~S_IFMT;
    if ((flags & AT_EMPTY_PATH_) && path[0] == '\0') {
        if (at_f == AT_FDCWD_)
            return generic_setattrat(AT_PWD, ".", make_attr(mode, mode), true);
        struct fd *fd FD_REF = f_get_retained(at_f);
        if (fd == NULL)
            return _EBADF;
        return generic_fsetattr(fd, make_attr(mode, mode));
    }
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    return generic_setattrat(at, path, make_attr(mode, mode), !(flags & AT_SYMLINK_NOFOLLOW_));
}

dword_t sys_fchmodat(fd_t at_f, addr_t path_addr, dword_t mode) {
    return do_fchmodat(at_f, path_addr, mode, 0);
}

dword_t sys_fchmodat2(fd_t at_f, addr_t path_addr, dword_t mode, dword_t flags) {
    return do_fchmodat(at_f, path_addr, mode, flags);
}

dword_t sys_chmod(addr_t path_addr, dword_t mode) {
    return sys_fchmodat(AT_FDCWD_, path_addr, mode);
}

// path_ok: the descriptor may be one of O_PATH (fchownat with AT_EMPTY_PATH).
static dword_t do_fchown(fd_t f, uid_t_ owner, uid_t_ group, bool path_ok) {
    STRACE("fchown(%d, %d, %d)", f, owner, group);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if ((fd->flags & O_PATH_) && !path_ok)
        return _EBADF;
    // realfs can't change ownership on host, silently succeed
    if (fd->mount->fs == &realfs)
        return mount_writable(fd_mount(fd)) ? 0 : _EROFS;
    int err;
    if (owner != (uid_t) -1) {
        err = generic_fsetattr(fd, make_attr(uid, owner));
        if (err < 0)
            return err;
    }
    if (group != (uid_t) -1) {
        err = generic_fsetattr(fd, make_attr(gid, group));
        if (err < 0)
            return err;
    }
    return 0;
}

dword_t sys_fchown32(fd_t f, uid_t_ owner, uid_t_ group) {
    return do_fchown(f, owner, group, false);
}

dword_t sys_fchownat(fd_t at_f, addr_t path_addr, dword_t owner, dword_t group, int flags) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("fchownat(%d, \"%s\", %d, %d, %d)", at_f, path, owner, group, flags);
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    if ((flags & AT_EMPTY_PATH_) && path[0] == '\0') {
        if (at_f != AT_FDCWD_)
            return do_fchown(at_f, owner, group, true);
        strcpy(path, ".");
    }
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    // realfs can't change ownership on host, silently succeed
    if (at != AT_PWD && at->mount->fs == &realfs)
        return mount_writable(fd_mount(at)) ? 0 : _EROFS;
    int err;
    bool follow_links = flags & AT_SYMLINK_NOFOLLOW_ ? false : true;
    if (owner == (uid_t) -1 && group == (uid_t) -1) {
        // Neither changes, but the file must be there, and it loses the bits
        // that every chown takes away.
        struct statbuf stat;
        err = generic_statat(at, path, &stat, follow_links);
        if (err < 0 || setattr_chown_mode(stat.mode) == stat.mode)
            return err;
        return generic_setattrat(at, path, make_attr(mode, setattr_chown_mode(stat.mode) & 07777), follow_links);
    }
    if (owner != (uid_t) -1) {
        err = generic_setattrat(at, path, make_attr(uid, owner), follow_links);
        if (err < 0)
            return err;
    }
    if (group != (uid_t) -1) {
        err = generic_setattrat(at, path, make_attr(gid, group), follow_links);
        if (err < 0)
            return err;
    }
    return 0;
}

dword_t sys_chown32(addr_t path_addr, uid_t_ owner, uid_t_ group) {
    return sys_fchownat(AT_FDCWD_, path_addr, owner, group, 0);
}

dword_t sys_lchown(addr_t path_addr, uid_t_ owner, uid_t_ group) {
    return sys_fchownat(AT_FDCWD_, path_addr, owner, group, AT_SYMLINK_NOFOLLOW_);
}

// A file made longer than RLIMIT_FSIZE: SIGXFSZ, and the call is EFBIG.
static bool fsize_exceeded(off_t_ size) {
    if (rlimit(RLIMIT_FSIZE_) == RLIM_INFINITY_ || (qword_t) size <= rlimit(RLIMIT_FSIZE_))
        return false;
    send_signal(current, SIGXFSZ_, SIGINFO_NIL);
    return true;
}

// ARM64: 64-bit values passed in single registers
dword_t sys_truncate64(addr_t path_addr, off_t_ size) {
    STRACE("truncate64(%#x, %lld [0x%llx])", path_addr, (long long)size, (unsigned long long)size);
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    if (size < 0)
        return _EINVAL;
    if (fsize_exceeded(size))
        return _EFBIG;
    return generic_setattrat(AT_PWD, path, make_attr(size, size), true);
}

dword_t sys_ftruncate64(fd_t f, off_t_ size) {
    STRACE("ftruncate64(%d, %lld [0x%llx])", f, (long long)size, (unsigned long long)size);
    if (size < 0)
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    // Only through a descriptor open for writing, as on Linux.
    if (!(fd->flags & (O_WRONLY_ | O_RDWR_)) || !S_ISREG(fd->type))
        return _EINVAL;
    if (fsize_exceeded(size))
        return _EFBIG;
    return generic_fsetattr(fd, make_attr(size, size));
}

// The type of an open file (S_IFMT bits), also for one whose type was not
// kept when it was opened.
static mode_t_ fd_file_type(struct fd *fd) {
    mode_t_ type = fd->type;
    if (type == 0 && fd->mount != NULL) {
        struct statbuf stat;
        if (fd->mount->fs->fstat(fd, &stat) >= 0)
            type = stat.mode & S_IFMT;
    }
    return type;
}

// Makes a range of a file inside its size read as zeros. What is a hole
// already is left one.
static int zero_range(struct fd *fd, off_t_ start, off_t_ end) {
    if (fd->ops->pread == NULL || fd->ops->pwrite == NULL)
        return _EOPNOTSUPP;
    const size_t chunk = 64 * 1024;
    char *buf = malloc(chunk);
    if (buf == NULL)
        return _ENOMEM;
    int err = 0;
    while (start < end && err == 0) {
        size_t want = end - start < (off_t_) chunk ? (size_t) (end - start) : chunk;
        lock(&fd->lock);
        ssize_t n = fd->ops->pread(fd, buf, want, start);
        // Open for writing only: write without looking.
        bool dirty = n < 0;
        if (n < 0)
            n = want;
        for (ssize_t i = 0; i < n && !dirty; i++)
            dirty = buf[i] != 0;
        if (n > 0 && dirty) {
            memset(buf, 0, n);
            n = fd->ops->pwrite(fd, buf, n, start);
        }
        unlock(&fd->lock);
        if (n <= 0) {
            err = n;
            break;
        }
        start += n;
    }
    free(buf);
    return err;
}

dword_t sys_fallocate(fd_t f, dword_t mode, off_t_ offset, off_t_ len) {
    STRACE("fallocate(%d, %#x, %lld, %lld)", f, mode, (long long) offset, (long long) len);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (offset < 0 || len <= 0)
        return _EINVAL;
    bool keep = mode & FALLOC_FL_KEEP_SIZE_;
    bool punch = mode & FALLOC_FL_PUNCH_HOLE_, zero = mode & FALLOC_FL_ZERO_RANGE_;
    if ((mode & ~(FALLOC_FL_KEEP_SIZE_ | FALLOC_FL_PUNCH_HOLE_ | FALLOC_FL_ZERO_RANGE_)) ||
            (punch && (zero || !keep)))
        return _EOPNOTSUPP;
    if ((fd->flags & O_PATH_) || !(fd->flags & (O_WRONLY_ | O_RDWR_)))
        return _EBADF;
    mode_t_ type = fd_file_type(fd);
    if (S_ISFIFO(type))
        return _ESPIPE;
    if (S_ISDIR(type))
        return _EISDIR;
    if (!S_ISREG(type) || fd->mount == NULL || fd->mount->fs->fstat == NULL)
        return _ENODEV;
    off_t_ end;
    if (__builtin_add_overflow(offset, len, &end))
        return _EFBIG;
    struct statbuf statbuf = {};
    int err = fd->mount->fs->fstat(fd, &statbuf);
    if (err < 0)
        return err;
    off_t_ size = statbuf.size;
    int seals = tmpfs_get_seals(fd);
    if (seals > 0 && (((punch || zero) && (seals & (F_SEAL_WRITE_ | F_SEAL_FUTURE_WRITE_))) ||
            ((seals & F_SEAL_GROW_) && !keep && end > size)))
        return _EPERM;
    bool grows = !keep && end > size;
    if (grows && fsize_exceeded(end))
        return _EFBIG;
    fd_priv_written(fd);
    err = fd->ops->fallocate == NULL ? _EOPNOTSUPP :
        fd->ops->fallocate(fd, mode & ~(dword_t) FALLOC_FL_KEEP_SIZE_, offset, len);
    if (err == _EOPNOTSUPP)
        err = punch || zero ? zero_range(fd, offset, end < size ? end : size) : 0;
    fd_priv_written(fd);
    if (err < 0)
        return err;
    if (grows)
        return generic_fsetattr(fd, make_attr(size, end));
    if (fsnotify_active())
        fsnotify_fd_event(fd, IN_MODIFY_);
    return 0;
}

dword_t sys_mkdirat(fd_t at_f, addr_t path_addr, mode_t_ mode) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("mkdirat(%d, %s, 0%o)", at_f, path, mode);
    struct fd *at FD_REF = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    apply_umask(&mode);
    mode &= 01777;
    return generic_mkdirat(at, path, mode);
}

dword_t sys_mkdir(addr_t path_addr, mode_t_ mode) {
    return sys_mkdirat(AT_FDCWD_, path_addr, mode);
}

dword_t sys_rmdir(addr_t path_addr) {
    char path[MAX_PATH];
    int path_err = user_read_path(path_addr, path, sizeof(path));
    if (path_err < 0)
        return path_err;
    STRACE("rmdir(%s)", path);
    return generic_rmdirat(AT_PWD, path);
}

dword_t sys_fsync(fd_t f) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    // Pipes, sockets and terminals have nothing to write out.
    mode_t_ type = fd_file_type(fd);
    if (S_ISFIFO(type) || S_ISSOCK(type) || S_ISCHR(type) || fd->ops == &socket_fdops)
        return _EINVAL;
    int err = 0;
    if (fd->ops->fsync)
        err = fd->ops->fsync(fd);
    return err;
}

int_t sys_syncfs(fd_t f) {
    STRACE("syncfs(%d)", f);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL || (fd->flags & O_PATH_))
        return _EBADF;
    // What the file system holds goes to the host as it is written, which
    // takes care of the rest; this file is made sure of.
    return fd->ops->fsync && S_ISREG(fd_file_type(fd)) ? fd->ops->fsync(fd) : 0;
}

int_t sys_readahead(fd_t f, off_t_ offset, size_t count) {
    STRACE("readahead(%d, %lld, %zu)", f, (long long) offset, count);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL || (fd->flags & O_PATH_) || (fd->flags & O_ACCMODE_) == O_WRONLY_)
        return _EBADF;
    if (!S_ISREG(fd_file_type(fd)))
        return _EINVAL;
    return 0; // a hint
}

#define SYNC_FILE_RANGE_WAIT_BEFORE_ 1
#define SYNC_FILE_RANGE_WRITE_ 2
#define SYNC_FILE_RANGE_WAIT_AFTER_ 4

// sync_file_range, AArch64's call 84 (fd, offset, nbytes, flags), with
// Linux's checks. SYNC_FILE_RANGE_WRITE alone only starts write-out (the
// host does that by itself); a wait flag makes it a data sync of the whole
// file, which covers the range.
dword_t sys_sync_file_range(fd_t f, off_t_ offset, off_t_ nbytes, uint_t flags) {
    STRACE("sync_file_range(%d, %lld, %lld, %#x)", f, (long long) offset, (long long) nbytes, flags);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->flags & O_PATH_)
        return _EBADF;
    if (flags & ~(SYNC_FILE_RANGE_WAIT_BEFORE_ | SYNC_FILE_RANGE_WRITE_ | SYNC_FILE_RANGE_WAIT_AFTER_))
        return _EINVAL;
    if (offset < 0 || nbytes < 0 || offset > INT64_MAX - nbytes)
        return _EINVAL;
    mode_t_ type = fd->type;
    if (type == 0 && fd->mount != NULL) {
        struct statbuf stat;
        if (fd->mount->fs->fstat(fd, &stat) >= 0)
            type = stat.mode & S_IFMT;
    }
    if (!S_ISREG(type) && !S_ISDIR(type) && !S_ISBLK(type) && !S_ISLNK(type))
        return _ESPIPE;
    if (!(flags & (SYNC_FILE_RANGE_WAIT_BEFORE_ | SYNC_FILE_RANGE_WAIT_AFTER_)))
        return 0;
    if (fd->ops->fsync)
        return fd->ops->fsync(fd);
    return 0;
}

// A file's own position (Linux's f_pos), when no offset is given.
static off_t_ fd_position(struct fd *fd) {
    lock(&fd->lock);
    off_t_ pos = fd->ops->lseek(fd, 0, LSEEK_CUR);
    unlock(&fd->lock);
    return pos;
}

static void fd_set_position(struct fd *fd, off_t_ pos) {
    lock(&fd->lock);
    fd->ops->lseek(fd, pos, LSEEK_SET);
    unlock(&fd->lock);
}

dword_t sys_sendfile(fd_t out_fd, fd_t in_fd, addr_t offset_addr, size_t count) {
    return sys_sendfile64(out_fd, in_fd, offset_addr, count);
}
dword_t sys_sendfile64(fd_t out_fd, fd_t in_fd, addr_t offset_addr, size_t count) {
    STRACE("sendfile64(%d, %d, 0x%x, %zu)", out_fd, in_fd, offset_addr, count);
    off_t_ offset = 0;
    if (offset_addr != 0 && user_get(offset_addr, offset))
        return _EFAULT;
    struct fd *in FD_REF = f_get_retained(in_fd);
    if (in == NULL || (in->flags & O_PATH_) || (in->flags & O_ACCMODE_) == O_WRONLY_)
        return _EBADF;
    struct fd *out FD_REF = f_get_retained(out_fd);
    // The flags of a pipe or socket are not kept here; its write says EBADF.
    if (out == NULL || (out->flags & O_PATH_) || (S_ISREG(out->type) && (out->flags & O_ACCMODE_) == O_RDONLY_))
        return _EBADF;
    if (S_ISDIR(in->type) || (!in->ops->pread && !(in->ops->read && in->ops->lseek)))
        return offset_addr != 0 ? _ESPIPE : _EINVAL;
    if ((!out->ops->write && !out->ops->pwrite) || (S_ISREG(out->type) && (out->flags & O_APPEND_)))
        return _EINVAL;
    if (offset < 0 || (int64_t) count < 0)
        return _EINVAL;
    if (offset_addr == 0) {
        offset = fd_position(in);
        if (offset < 0)
            return _EINVAL;
    }
    if (count > MAX_RW_COUNT_)
        count = MAX_RW_COUNT_;

    // The input's position moves by what was written, never by what was
    // read: an output that takes less leaves the rest to be sent again.
    const size_t chunk = 64 * 1024;
    char *buf = malloc(chunk);
    if (buf == NULL)
        return _ENOMEM;
    size_t total = 0;
    ssize_t res = 0;
    while (total < count) {
        size_t want = count - total < chunk ? count - total : chunk;
        lock(&in->lock);
        res = fd_pread_buf(in, buf, want, offset);
        unlock(&in->lock);
        if (res <= 0)
            break;
        ssize_t nread = res;
        res = rw_call(out, buf, nread, true, false, 0);
        if (res <= 0)
            break;
        total += res;
        offset += res;
        // A signal ends it, as on Linux: two gigabytes to a slow reader, or
        // of zeros, could not be stopped.
        if (res < nread || realfs_should_surface_eintr())
            break;
    }
    free(buf);
    if (total == 0 && res < 0)
        return res;
    if (offset_addr == 0)
        fd_set_position(in, offset);
    else if (user_put(offset_addr, offset))
        return _EFAULT;
    return total;
}
// Linux's MAX_RW_COUNT: the most one call copies.
#define COPY_FILE_RANGE_MAX_ 0x7ffff000

dword_t sys_copy_file_range(fd_t in_fd, addr_t in_off_addr, fd_t out_fd,
        addr_t out_off_addr, qword_t len, uint_t flags) {
    STRACE("copy_file_range(%d, 0x%x, %d, 0x%x, %llu, %d)", in_fd, in_off_addr, out_fd, out_off_addr,
            (unsigned long long) len, flags);
    if (flags != 0)
        return _EINVAL;
    struct fd *in FD_REF = f_get_retained(in_fd);
    if (in == NULL)
        return _EBADF;
    struct fd *out FD_REF = f_get_retained(out_fd);
    if (out == NULL)
        return _EBADF;
    // As Linux (generic_file_rw_checks): regular files only, the input open
    // for reading and the output for writing, not appending. A pipe or
    // socket waited here, and lost what it had read when the write failed.
    mode_t_ in_type = fd_file_type(in), out_type = fd_file_type(out);
    if (S_ISDIR(in_type) || S_ISDIR(out_type))
        return _EISDIR;
    if (!S_ISREG(in_type) || !S_ISREG(out_type))
        return _EINVAL;
    if ((in->flags & O_PATH_) || (out->flags & O_PATH_) ||
            (in->flags & O_ACCMODE_) == O_WRONLY_ || (out->flags & O_ACCMODE_) == O_RDONLY_ ||
            (out->flags & O_APPEND_))
        return _EBADF;
    if (!in->ops->pread || !out->ops->pwrite || !in->ops->lseek || !out->ops->lseek)
        return _EINVAL;

    off_t_ in_pos, out_pos;
    if (in_off_addr != 0) {
        if (user_get(in_off_addr, in_pos))
            return _EFAULT;
    } else {
        in_pos = fd_position(in);
    }
    if (out_off_addr != 0) {
        if (user_get(out_off_addr, out_pos))
            return _EFAULT;
    } else {
        out_pos = fd_position(out);
    }
    // A negative offset given is EOVERFLOW (as the end of the range wraps)
    // or, for nothing to copy, EINVAL; a position that cannot be read is
    // the file's error.
    if (in_pos < 0)
        return in_off_addr == 0 ? in_pos : len > 0 ? _EOVERFLOW : _EINVAL;
    if (out_pos < 0)
        return out_off_addr == 0 ? out_pos : len > 0 ? _EOVERFLOW : _EINVAL;
    // A file is not copied over the part it is read from, which ends with the
    // file.
    struct statbuf in_stat, out_stat;
    if (in->mount != NULL && in->mount == out->mount && in->mount->fs->fstat != NULL &&
            in->mount->fs->fstat(in, &in_stat) == 0 && out->mount->fs->fstat(out, &out_stat) == 0 &&
            in_stat.inode == out_stat.inode) {
        uint64_t rest = (uint64_t) in_pos < in_stat.size ? in_stat.size - (uint64_t) in_pos : 0;
        if (len > rest)
            len = rest;
        if ((uint64_t) out_pos < (uint64_t) in_pos + len && (uint64_t) in_pos < (uint64_t) out_pos + len)
            return _EINVAL;
    }
    if (len > COPY_FILE_RANGE_MAX_)
        len = COPY_FILE_RANGE_MAX_;

    // Both positions move by what was written, never by what was read: a
    // write that fails or ends short (a signal while it waits, a full
    // disk) leaves the rest of what was read to be copied again. An _EINTR
    // is tried again only when no guest signal is behind it.
    char buf[4096];
    dword_t remaining = len, total = 0;
    int err = 0;
    while (remaining > 0) {
        size_t chunk = remaining < sizeof(buf) ? remaining : sizeof(buf);
        ssize_t nread;
        do {
            nread = in->ops->pread(in, buf, chunk, in_pos);
        } while (nread == _EINTR && !realfs_should_surface_eintr());
        if (nread <= 0) {
            err = nread;
            break;
        }
        ssize_t nwritten;
        fd_priv_written(out);
        do {
            nwritten = out->ops->pwrite(out, buf, nread, out_pos);
        } while (nwritten == _EINTR && !realfs_should_surface_eintr());
        if (nwritten <= 0) {
            err = nwritten;
            break;
        }
        fd_priv_written(out);
        if (fsnotify_active())
            fsnotify_fd_event(out, IN_MODIFY_);
        in_pos += nwritten;
        out_pos += nwritten;
        total += nwritten;
        remaining -= nwritten;
        if (nwritten < nread || signal_fatal_pending())
            break;
    }
    if (total == 0 && err < 0)
        return err;

    if (in_off_addr != 0) {
        if (user_put(in_off_addr, in_pos))
            return _EFAULT;
    } else {
        fd_set_position(in, in_pos);
    }
    if (out_off_addr != 0) {
        if (user_put(out_off_addr, out_pos))
            return _EFAULT;
    } else {
        fd_set_position(out, out_pos);
    }
    return total;
}

// ARM64: posix_fadvise64 (syscall 223)
// Advises the kernel about file access patterns.
// Since we don't do kernel I/O optimization, we can safely ignore these hints.
dword_t sys_fadvise64(fd_t f, uint64_t offset, uint64_t len, dword_t advice) {
    STRACE("fadvise64(%d, %llu, %llu, %d)", f, offset, len, advice);

    // Validate file descriptor
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;

    if (fd->flags & O_PATH_)
        return _EBADF;
    if (S_ISFIFO(fd_file_type(fd)) || fd->ops == &socket_fdops)
        return _ESPIPE;
    if (advice > 5 || (int64_t) len < 0)
        return _EINVAL;

    // All advice values are valid hints that we simply ignore
    // POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL, POSIX_FADV_RANDOM,
    // POSIX_FADV_NOREUSE, POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED

    return 0;  // Success - hint acknowledged (and ignored)
}
