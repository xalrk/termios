// Extended attributes: setxattr, getxattr, listxattr, removexattr and their l
// and f forms (xattr(7)). The rules every file system shares are here; the
// file systems that keep attributes (the xattr functions of struct fs_ops in
// kernel/fs.h) only store them.
//
// Names. user.* is for regular files and directories and needs the file's
// read or write permission. trusted.* is root's, and no one else is told of
// it. security.* is kept for programs that copy it, may be read by anyone
// and written by root, and has no meaning here, with one exception: setting
// security.capability is refused with ENOTSUP. The kernel gives no program
// capabilities for it, and an installer that is told so can fall back to
// what works here, such as the set-user-ID bit, while one told that it was
// set would leave a program that cannot do its work. It reads as absent, so
// there is none for a write to the file to clear.
// system.posix_acl_access and system.posix_acl_default are not supported, as
// access control lists are not enforced.
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"

// The file a call names, by a path or by a descriptor.
struct xattr_file {
    struct mount *mount;
    struct mount *at;    // the mount it is reached through, whose flags count
    struct fd *fd;       // of an open file or directory, else NULL
    struct fd *held;     // the descriptor's reference
    bool mount_held;     // mount and at have references of their own
    bool writes;         // mount_write_begin was called for at
    struct statbuf stat;
    char path[MAX_PATH]; // on the mount, when fd is NULL
};

static bool has_prefix(const char *name, const char *prefix) {
    return strncmp(name, prefix, strlen(prefix)) == 0;
}

bool xattr_listed(const char *name) {
    return !has_prefix(name, "trusted.") || superuser();
}

static void file_done(struct xattr_file *file) {
    if (file->writes)
        mount_write_end(file->at);
    if (file->mount_held) {
        mount_release(file->at);
        mount_release(file->mount);
    }
    if (file->held != NULL)
        fd_close(file->held);
}

static int file_by_path(struct xattr_file *file, addr_t path_addr, bool follow) {
    char path[MAX_PATH];
    file->fd = file->held = NULL;
    file->mount_held = file->writes = false;
    int err = user_read_path(path_addr, path, sizeof(path));
    if (err < 0)
        return err;
    err = path_normalize(AT_PWD, path, file->path, follow ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    file->mount = mount_lookup(file->path, &file->at);
    file->mount_held = true;
    return file->mount->fs->stat(file->mount, file->path, &file->stat);
}

static int file_by_fd(struct xattr_file *file, fd_t f) {
    file->mount_held = file->writes = false;
    file->held = f_get_retained(f);
    struct fd *fd = file->fd = file->held;
    if (fd == NULL || (fd->flags & O_PATH_))
        return _EBADF;
    file->mount = fd->mount;
    file->at = fd_mount(fd);
    int err = fd->mount->fs->fstat(fd, &file->stat);
    if (err < 0)
        return err;
    // An open device or FIFO belongs to its driver, not to the file system
    // its node is on: found by its path, as utimensat does.
    if (!S_ISREG(file->stat.mode) && !S_ISDIR(file->stat.mode) && fd->mount->fs->getxattr != NULL) {
        file->fd = NULL;
        return fd->mount->fs->getpath(fd, file->path);
    }
    return 0;
}

// Linux's xattr_permission.
static int xattr_permission(struct statbuf *stat, const char *name, bool write) {
    if (has_prefix(name, "system."))
        return 0;
    if (has_prefix(name, "security."))
        return !write || superuser() ? 0 : _EPERM;
    if (has_prefix(name, "trusted."))
        return superuser() ? 0 : write ? _EPERM : _ENODATA;
    if (has_prefix(name, "user.")) {
        mode_t_ mode = stat->mode;
        if (!S_ISREG(mode) && !S_ISDIR(mode))
            return write ? _EPERM : _ENODATA;
        // Everyone may write to a directory such as /tmp; its attributes are
        // still its owner's.
        if (S_ISDIR(mode) && (mode & S_ISVTX) && write && !fs_superuser() && current->fsuid != stat->uid)
            return _EPERM;
    }
    return access_check(stat, write ? AC_W : AC_R);
}

int xattr_check(mode_t_ mode, uid_t_ uid, uid_t_ gid, const char *name, bool write) {
    struct statbuf stat = {.mode = mode, .uid = uid, .gid = gid};
    return xattr_permission(&stat, name, write);
}

// Whether the file system keeps attributes of this name: 0, or an error.
static int xattr_supported(struct xattr_file *file, const char *name) {
    const struct fs_ops *fs = file->mount->fs;
    if (fs->getxattr == NULL || strcmp(name, "system.posix_acl_access") == 0 ||
            strcmp(name, "system.posix_acl_default") == 0)
        return _ENOTSUP;
    // The daemon of a FUSE mount decides about every other name.
    if (fs == &fusefs)
        return 0;
    static const char *const kinds[] = {"user.", "trusted.", "security."};
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
        if (has_prefix(name, kinds[i]))
            return name[strlen(kinds[i])] == '\0' ? _EINVAL : 0;
    return _ENOTSUP;
}

static int read_name(addr_t name_addr, char *name) {
    switch (user_read_string(name_addr, name, XATTR_NAME_MAX_ + 1)) {
        case 0: return name[0] == '\0' ? _ERANGE : 0;
        case 2: return _ERANGE;
        default: return _EFAULT;
    }
}

static void changed(struct xattr_file *file) {
    if (!fsnotify_active())
        return;
    if (file->fd != NULL)
        fsnotify_fd_event(file->fd, IN_ATTRIB_);
    else
        fsnotify_path_changed(file->mount, file->path, IN_ATTRIB_);
}

// How a call names its file: which is a path's address, followed at a link at
// its end or not, or a descriptor.
enum by { BY_PATH, BY_LINK, BY_FD };
static int find_file(struct xattr_file *file, enum by by, uint64_t which) {
    return by == BY_FD ? file_by_fd(file, (fd_t) which) : file_by_path(file, (addr_t) which, by == BY_PATH);
}

// The same for a file to be changed: EROFS on a read-only mount.
static int find_file_to_change(struct xattr_file *file, enum by by, uint64_t which) {
    int err = find_file(file, by, which);
    if (err == 0)
        err = mount_write_begin(file->at);
    file->writes = err == 0;
    return err;
}

static dword_t do_setxattr(enum by by, uint64_t which, addr_t name_addr, addr_t value_addr, qword_t size, dword_t flags) {
    char name[XATTR_NAME_MAX_ + 1];
    if (flags & ~(XATTR_CREATE_ | XATTR_REPLACE_))
        return _EINVAL;
    int err = read_name(name_addr, name);
    if (err < 0)
        return err;
    if (size > XATTR_SIZE_MAX_)
        return _E2BIG;
    char *value = malloc(size + 1);
    if (value == NULL)
        return _ENOMEM;
    if (size != 0 && user_read(value_addr, value, size)) {
        free(value);
        return _EFAULT;
    }
    STRACE("setxattr(\"%s\", %llu, %#x)", name, (unsigned long long) size, flags);

    struct xattr_file file;
    err = find_file_to_change(&file, by, which);
    if (err == 0)
        err = xattr_permission(&file.stat, name, true);
    if (err == 0)
        err = strcmp(name, "security.capability") == 0 ? _ENOTSUP : xattr_supported(&file, name);
    if (err == 0)
        err = file.mount->fs->setxattr(file.mount, file.path, file.fd, name, value, size, flags);
    if (err == 0)
        changed(&file);
    file_done(&file);
    free(value);
    return err;
}

static dword_t do_removexattr(enum by by, uint64_t which, addr_t name_addr) {
    char name[XATTR_NAME_MAX_ + 1];
    int err = read_name(name_addr, name);
    if (err < 0)
        return err;
    STRACE("removexattr(\"%s\")", name);
    struct xattr_file file;
    err = find_file_to_change(&file, by, which);
    if (err == 0)
        err = xattr_permission(&file.stat, name, true);
    if (err == 0)
        err = xattr_supported(&file, name);
    if (err == 0)
        err = file.mount->fs->removexattr(file.mount, file.path, file.fd, name);
    if (err == 0)
        changed(&file);
    file_done(&file);
    return err;
}

// Gives the caller what a file system put in value: the result of getxattr
// and listxattr.
static ssize_t give(ssize_t res, char *value, addr_t value_addr, size_t size) {
    if (res > 0 && size != 0 && user_write(value_addr, value, res))
        res = _EFAULT;
    // Larger than any buffer the call would fill.
    if (res == _ERANGE && size >= XATTR_SIZE_MAX_)
        res = _E2BIG;
    free(value);
    return res;
}

static dword_t do_getxattr(enum by by, uint64_t which, addr_t name_addr, addr_t value_addr, qword_t size) {
    char name[XATTR_NAME_MAX_ + 1];
    int err = read_name(name_addr, name);
    if (err < 0)
        return err;
    STRACE("getxattr(\"%s\", %llu)", name, (unsigned long long) size);
    if (size > XATTR_SIZE_MAX_)
        size = XATTR_SIZE_MAX_;
    struct xattr_file file;
    ssize_t res = find_file(&file, by, which);
    if (res == 0)
        res = xattr_permission(&file.stat, name, false);
    if (res == 0)
        res = xattr_supported(&file, name);
    // Never set on a file system of our own; ls asks for it on every file.
    if (res == 0 && strcmp(name, "security.capability") == 0 && file.mount->fs != &fusefs)
        res = _ENODATA;
    char *value = NULL;
    if (res == 0 && size != 0 && (value = malloc(size)) == NULL)
        res = _ENOMEM;
    if (res == 0)
        res = file.mount->fs->getxattr(file.mount, file.path, file.fd, name, value, size);
    file_done(&file);
    return give(res, value, value_addr, size);
}

static dword_t do_listxattr(enum by by, uint64_t which, addr_t list_addr, qword_t size) {
    STRACE("listxattr(%llu)", (unsigned long long) size);
    if (size > XATTR_LIST_MAX_)
        size = XATTR_LIST_MAX_;
    struct xattr_file file;
    ssize_t res = find_file(&file, by, which);
    // A file system without attributes has an empty list of them.
    bool keeps = res == 0 && file.mount->fs->listxattr != NULL;
    char *list = NULL;
    if (keeps && size != 0 && (list = malloc(size)) == NULL)
        res = _ENOMEM;
    if (keeps && res == 0)
        res = file.mount->fs->listxattr(file.mount, file.path, file.fd, list, size);
    file_done(&file);
    return give(res, list, list_addr, size);
}

dword_t sys_setxattr(addr_t path, addr_t name, addr_t value, qword_t size, dword_t flags) {
    return do_setxattr(BY_PATH, path, name, value, size, flags);
}
dword_t sys_lsetxattr(addr_t path, addr_t name, addr_t value, qword_t size, dword_t flags) {
    return do_setxattr(BY_LINK, path, name, value, size, flags);
}
dword_t sys_fsetxattr(fd_t f, addr_t name, addr_t value, qword_t size, dword_t flags) {
    return do_setxattr(BY_FD, (uint64_t) f, name, value, size, flags);
}
dword_t sys_getxattr(addr_t path, addr_t name, addr_t value, qword_t size) {
    return do_getxattr(BY_PATH, path, name, value, size);
}
dword_t sys_lgetxattr(addr_t path, addr_t name, addr_t value, qword_t size) {
    return do_getxattr(BY_LINK, path, name, value, size);
}
dword_t sys_fgetxattr(fd_t f, addr_t name, addr_t value, qword_t size) {
    return do_getxattr(BY_FD, (uint64_t) f, name, value, size);
}
dword_t sys_listxattr(addr_t path, addr_t list, qword_t size) {
    return do_listxattr(BY_PATH, path, list, size);
}
dword_t sys_llistxattr(addr_t path, addr_t list, qword_t size) {
    return do_listxattr(BY_LINK, path, list, size);
}
dword_t sys_flistxattr(fd_t f, addr_t list, qword_t size) {
    return do_listxattr(BY_FD, (uint64_t) f, list, size);
}
dword_t sys_removexattr(addr_t path, addr_t name) {
    return do_removexattr(BY_PATH, path, name);
}
dword_t sys_lremovexattr(addr_t path, addr_t name) {
    return do_removexattr(BY_LINK, path, name);
}
dword_t sys_fremovexattr(fd_t f, addr_t name) {
    return do_removexattr(BY_FD, (uint64_t) f, name);
}
