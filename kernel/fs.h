#ifndef FS_H
#define FS_H

#include "misc.h"
#include "util/list.h"
#include "fs/stat.h"
#include "fs/dev.h"
#include "fs/fake-db.h"
#include "fs/fix_path.h"
#include "kernel/memory.h"
#include "kernel/xattr.h"
#include <dirent.h>
#include <sqlite3.h>

struct fs_info {
    atomic_uint refcount;
    mode_t_ umask;
    struct fd *pwd;
    struct fd *root;
    lock_t lock;
};
struct fs_info *fs_info_new(void);
struct fs_info *fs_info_copy(struct fs_info *fs);
void fs_info_release(struct fs_info *fs);

void fs_chdir(struct fs_info *fs, struct fd *pwd);

#define MAX_PATH 4096
#define MAX_NAME 256

struct attr {
    enum attr_type {
        attr_uid,
        attr_gid,
        attr_mode,
        attr_size,
        // Clears S_ISUID, and S_ISGID as a write does, and nothing else: read
        // and changed under the file system's own lock, so that a chmod made
        // at the same moment stays.
        attr_kill_priv,
    } type;
    union {
        uid_t_ uid;
        uid_t_ gid;
        mode_t_ mode;
        off_t_ size;
    };
    // Made by the kernel itself (clearing set-user-ID on a write by another
    // user): the file system skips its permission check.
    bool forced;
};
#define make_attr(_type, thing) \
    ((struct attr) {.type = attr_##_type, ._type = thing})
#define make_forced_attr(_type, thing) \
    ((struct attr) {.type = attr_##_type, ._type = thing, .forced = true})

#define make_kill_priv_attr() ((struct attr) {.type = attr_kill_priv, .forced = true})

#define AT_SYMLINK_NOFOLLOW_ 0x100
#define AT_EMPTY_PATH_ 0x1000
#define AT_SYMLINK_FOLLOW_ 0x400

struct fd *generic_open(const char *path, int flags, int mode);
// openat2(2)'s RESOLVE_ flags: N_ flags for the walk (fs/path.h).
struct open_walk {
    int flags;
    bool in_root;
};
struct fd *generic_openat_how(struct fd *at, const char *path, int flags, int mode, const struct open_walk *how);
struct fd *generic_openat(struct fd *at, const char *path, int flags, int mode);
// Opens a program or an interpreter to run it: a regular file, with execute
// permission in place of read permission. For exec only: what comes back must
// never reach the guest.
struct fd *generic_open_exec(struct fd *at, const char *path, int flags);
// The same for the file an O_PATH descriptor names.
struct fd *generic_open_exec_fd(struct fd *named);
// While a program is started from the file, it is not opened for writing.
// ETXTBSY if it is open for writing now. Each success needs one end.
int fd_exec_begin(struct fd *fd);
void fd_exec_end(struct fd *fd);
struct fd *generic_open_in_fs(struct fs_info *fs, const char *path, int flags, int mode);
int generic_getpath(struct fd *fd, char *buf);
// Paths as a process inside a chroot sees them. generic_getpath gives the
// path from the root of all mounts; these give it from the current task's
// root (current->fs->root). The root's own path, "" for "/"; the caller
// holds no fs_info lock:
int current_root_path(char *out);
// Path made relative to root (from current_root_path), in place. False,
// with path unchanged, when it lies outside root (or is no path, such as
// "pipe:[5]").
bool path_strip_root(char *path, const char *root);
// generic_getpath, then path_strip_root against the current task's root;
// *outside (may be NULL) tells whether the path lies outside it, where
// Linux shows the full path in /proc links and getcwd(2) prefixes
// "(unreachable)".
int generic_getpath_seen(struct fd *fd, char *buf, bool *outside);
// A first name for the file fd is open on, made with O_TMPFILE.
int generic_link_open(struct fd *fd, struct fd *dst_at, const char *dst_raw);
// The key of a file handle for the file fd is open on: EOPNOTSUPP where there
// are none. generic_open_handle opens the file such a handle names, on the
// mount in is on, for the caller to have checked the right to it: ESTALE if
// it is gone or cannot be seen from here.
int fd_handle_key(struct fd *fd, uint64_t *key);
struct fd *generic_open_handle(struct fd *in, ino_t inode, uint64_t key, int flags);
int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow_links);
int generic_unlinkat(struct fd *at, const char *path);
int generic_rmdirat(struct fd *at, const char *path);
int generic_renameat(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst);
#define RENAME_NOREPLACE_ (1 << 0)
#define RENAME_EXCHANGE_ (1 << 1)
int generic_renameat2(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst, int flags);
int generic_symlinkat(const char *target, struct fd *at, const char *link);
// mknod as the system call does it: EEXIST when the name exists.
int generic_mknodat_excl(struct fd *at, const char *path, mode_t_ mode, dev_t_ dev);
// For the app's own start-up code only, never for a guest system call: makes
// sure the node is there. An existing node of the same type (and device
// number) is left as it is; anything else at the name is removed first.
int generic_mknodat(struct fd *at, const char *path, mode_t_ mode, dev_t_ dev);
int generic_seek(struct fd *fd, off_t_ off, int whence, size_t size);
#define AC_R 4
#define AC_W 2
#define AC_X 1
#define AC_F 0
int generic_accessat(struct fd *dirfd, const char *path, int mode, bool follow_links);
int generic_statat(struct fd *at, const char *path, struct statbuf *stat, bool follow_links);
int generic_setattrat(struct fd *at, const char *path, struct attr attr, bool follow_links);
int generic_utime(struct fd *at, const char *path, struct timespec atime, struct timespec mtime, bool follow_links);
int generic_futime(struct fd *fd, struct timespec atime, struct timespec mtime); // of the open file itself
ssize_t generic_readlinkat(struct fd *at, const char *path, char *buf, size_t bufsize);
int generic_mkdirat(struct fd *at, const char *path, mode_t_ mode);

int access_check(struct statbuf *stat, int check);
// Owner and group of a file the current task makes in a directory with this
// mode and group: a set-group-ID directory passes its group on, and to a new
// directory the bit itself. Changes *mode as Linux does.
uid_t_ new_file_gid(mode_t_ dir_mode, uid_t_ dir_gid, mode_t_ *mode);
// Whether the current task is in the group: its effective group or one of
// its supplementary groups.
bool current_in_group(uid_t_ gid);
// Linux's rules for chown, chgrp and chmod by the current task on a file with
// this owner and group: 0, or _EPERM. May clear S_ISGID in attr->mode.
int setattr_check(uid_t_ uid, uid_t_ gid, struct attr *attr);
// The mode a change of owner or group leaves (S_ISUID and S_ISGID cleared).
mode_t_ setattr_chown_mode(mode_t_ mode);

struct mount {
    // The path it is mounted on, "" for the root. MS_MOVE changes it: read
    // it with mounts_lock held.
    const char *point;
    const char *source;
    const char *info; // changed by a remount: with mounts_lock held too
    int flags;
    const struct fs_ops *fs;
    unsigned refcount;
    unsigned id; // shown in /proc/PID/mountinfo; never reused
    // Lazily unmounted: off the mount list, freed with its last reference.
    bool detached;
    struct list mounts;

    int root_fd;
    union {
        void *data;
        struct fakefs_db fakefs;
    };

    // A bind mount (MS_BIND) shows a part of a file system mounted already.
    // The file system's operations are always called with that first mount,
    // origin, never with the bind mount, which has the flags, the mount
    // point, and in root the path in the file system it shows ("" for all of
    // it, NULL as well). mounts_lock guards root and the counts.
    struct mount *origin;
    const char *root;
    unsigned binds; // references held by bind mounts of it
    // The file system itself is read-only, through every mount of it (a
    // mount or remount without MS_BIND). Kept in origin.
    bool sb_readonly;
    // Flags no remount takes away: those the file system set for itself (a
    // FUSE mount of a user) and those the app mounted it with.
    int locked_flags;
    // Files open for writing and changes under way, through this mount and,
    // in origin, through every mount of the file system.
    unsigned writers, sb_writers;
};
extern lock_t mounts_lock;

// The mount a path is on, with a reference, which must be released.
struct mount *mount_find(char *path);
void mount_retain(struct mount *mount);
void mount_release(struct mount *mount);
// Makes a normalized path relative to its file system, in place, and returns
// the mount to call the file system with; *at gets the mount the path is on
// (the same one, or a bind mount of it). Both are references. at may be NULL.
struct mount *mount_lookup(char *path, struct mount **at);
// The same for one step of a path walk: the flags of the mount the path is on,
// and whether the path is the mount point itself, which never is a link.
struct mount *mount_lookup_step(char *path, int *flags, bool *is_root);
// The mount an open file was reached through, whose flags count for it.
struct mount *fd_mount(struct fd *fd);

// Whether anything on the mount may be changed. For permission checks; a
// change is made between mount_write_begin, which fails with EROFS on a
// read-only mount and else keeps it from becoming one, and mount_write_end.
bool mount_writable(struct mount *mount);
// access_check for a file on the mount, which may be read-only or noexec.
int mount_access_check(struct mount *mount, struct statbuf *stat, int mode);
int mount_write_begin(struct mount *mount);
void mount_write_end(struct mount *mount);
// Names of a file system that are about to go or change. A bind mount shows
// what has a name, so none is made of a name on its way. With name_goes, name
// stands for nothing or for something else afterwards: EBUSY when a bind mount
// shows it, where Linux keeps what it showed. Bind mounts follow the names
// that only move (mounts_renamed). other may be NULL; both strings must stay
// until mount_names_end. Waits for others who change the same names, or those
// above or below them.
struct mount_names {
    struct list list;
    struct mount *origin;
    const char *name, *other;
};
int mount_names_begin(struct mount_names *names, struct mount *origin, const char *name, const char *other,
        bool name_goes);
void mount_names_end(struct mount_names *names);
// The name src became dst (exchange: and dst src): bind mounts follow.
void mounts_renamed(struct mount *origin, const char *src, const char *dst, bool exchange);
// Whether a mount is mounted on the path or below it.
bool contains_mount_point(const char *path);

// must hold mounts_lock while calling these, or traversing mounts
int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags);
// flags are umount2's MNT_DETACH and MNT_FORCE
int do_umount(const char *point, int flags);
int mount_remove(struct mount *mount);
// Newest first: the first mount in the list that covers a path is the one the
// path is on, since a mount hides whatever was mounted there or below before.
extern struct list mounts;

bool mount_param_flag(const char *info, const char *flag);

// open flags
#define O_ACCMODE_ 3
#define O_RDONLY_ 0
#define O_WRONLY_ (1 << 0)
#define O_RDWR_ (1 << 1)
#define O_CREAT_ (1 << 6)
#define O_EXCL_ (1 << 7)
#define O_NOCTTY_ (1 << 8)
#define O_TRUNC_ (1 << 9)
#define O_APPEND_ (1 << 10)
#define O_NONBLOCK_ (1 << 11)
/* arm64 overrides the asm-generic values for the three flags below
 * (arch/arm64/include/uapi/asm/fcntl.h, for AArch32 compat). O_DIRECTORY_ used
 * to carry the x86 value 1<<16, which no aarch64 guest ever sets — so the
 * generic_openat() ENOTDIR check never fired — while 1<<16 is arm64's O_DIRECT,
 * making O_DIRECT opens look like O_DIRECTORY ones. */
#define O_DIRECTORY_ (1 << 14)
#define O_NOFOLLOW_ (1 << 15)
#define O_ASYNC_ (1 << 13)
#define O_DIRECT_ (1 << 16)
#define O_LARGEFILE_ (1 << 17)
#define O_NOATIME_ (1 << 18)
#define O_CLOEXEC_ (1 << 19)
#define O_PATH_ (1 << 21)
#define O_TMPFILE_BIT_ (1 << 22) // O_TMPFILE is this with O_DIRECTORY

#define FALLOC_FL_KEEP_SIZE_ 0x01
#define FALLOC_FL_PUNCH_HOLE_ 0x02
#define FALLOC_FL_ZERO_RANGE_ 0x10

// generic ioctls
#define FIONREAD_ 0x541b
#define FIONBIO_ 0x5421
#define FIONCLEX_ 0x5450
#define FIOCLEX_ 0x5451
#define FIOASYNC_ 0x5452

// All operations are optional unless otherwise specified
struct fs_ops {
    const char *name;
    int magic;

    int (*mount)(struct mount *mount);
    int (*umount)(struct mount *mount);
    int (*statfs)(struct mount *mount, struct statfsbuf *stat);
    // Optional: takes the options of a remount. Without it they are ignored.
    int (*remount)(struct mount *mount, const char *info);
    // Optional: the device number stat reports for files of the mount, for
    // /proc/PID/mountinfo without a call that may wait (a FUSE daemon).
    dev_t_ (*dev)(struct mount *mount);

    struct fd *(*open)(struct mount *mount, const char *path, int flags, int mode); // required
    ssize_t (*readlink)(struct mount *mount, const char *path, char *buf, size_t bufsize);

    // These return _EPERM if not present
    int (*link)(struct mount *mount, const char *src, const char *dst);
    int (*unlink)(struct mount *mount, const char *path);
    int (*rmdir)(struct mount *mount, const char *path);
    int (*rename)(struct mount *mount, const char *src, const char *dst);
    // rename with RENAME_NOREPLACE_ or RENAME_EXCHANGE_; without it those are EINVAL
    int (*rename2)(struct mount *mount, const char *src, const char *dst, int flags);
    int (*symlink)(struct mount *mount, const char *target, const char *link);
    int (*mknod)(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev);
    int (*mkdir)(struct mount *mount, const char *path, mode_t_ mode);

    // There's a close function in both the fs and fd to handle device files
    // where, for instance, there's a real_fd needed for getpath and also a tty
    // reference, and both need to be released when the fd is closed.
    // If they are the same function, it will only be called once.
    int (*close)(struct fd *fd);

    int (*stat)(struct mount *mount, const char *path, struct statbuf *stat); // required
    int (*fstat)(struct fd *fd, struct statbuf *stat); // required
    int (*setattr)(struct mount *mount, const char *path, struct attr attr);
    int (*fsetattr)(struct fd *fd, struct attr attr);
    int (*utime)(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime);
    // Of an open file or directory. Without it, utime by its path.
    int (*futime)(struct fd *fd, struct timespec atime, struct timespec mtime);
    // Returns the path of the file descriptor, null terminated, buf must be at least MAX_PATH+1
    int (*getpath)(struct fd *fd, char *buf); // required

    int (*flock)(struct fd *fd, int operation);

    // Extended attributes (kernel/xattr.c, which checks names, sizes and
    // permissions): of the open regular file or directory fd, or, when fd is
    // NULL, of the file at path. A file system has all four or none; without
    // them the calls answer ENOTSUP, and the list is empty. getxattr returns
    // the value's length and listxattr that of the names, each with its zero
    // byte, without those xattr_listed hides; both only that when size is 0,
    // and ERANGE when size is too small. ENODATA for a name the file does not
    // have. setxattr's flags are XATTR_CREATE_ and XATTR_REPLACE_.
    ssize_t (*getxattr)(struct mount *mount, const char *path, struct fd *fd, const char *name, void *value, size_t size);
    int (*setxattr)(struct mount *mount, const char *path, struct fd *fd, const char *name, const void *value,
            size_t size, int flags);
    ssize_t (*listxattr)(struct mount *mount, const char *path, struct fd *fd, char *list, size_t size);
    int (*removexattr)(struct mount *mount, const char *path, struct fd *fd, const char *name);

    // Optional: a new file without a name in the directory at path, open with
    // flags (O_TMPFILE).
    struct fd *(*open_nameless)(struct mount *mount, const char *path, int flags, int mode);

    // Optional, both or none, for name_to_handle_at: a number that with the
    // inode number names the file fd is open on, now and later, and no file
    // that gets the inode number after it; and a path the inode has now.
    int (*handle_key)(struct fd *fd, uint64_t *key);
    int (*handle_path)(struct mount *mount, ino_t inode, char *path);

    // If present, called when all references to an inode_data for this
    // filesystem go away.
    void (*inode_orphaned)(struct mount *mount, ino_t inode);
};

struct mount *find_mount_and_trim_path(char *path);

// adhoc fs
struct fd *adhoc_fd_create(const struct fd_ops *ops);
struct fd *adhoc_fd_create_named(const struct fd_ops *ops, const char *name);
// this is for the "wtf is apple smoking" section
bool is_adhoc_fd(struct fd *fd);

// filesystems
extern const struct fs_ops procfs;
extern const struct fs_ops fakefs;
extern const struct fs_ops devptsfs;
extern const struct fs_ops tmpfs;
// A memfd_create(2) file: on a tmpfs of its own, unnamed (fs/tmp.c).
struct fd *tmpfs_memfd_create(const char *name, bool allow_sealing);
// fcntl F_ADD_SEALS and F_GET_SEALS; EINVAL when the file takes no seals.
int tmpfs_add_seals(struct fd *fd, dword_t seals);
#define F_SEAL_SEAL_ 0x01
#define F_SEAL_SHRINK_ 0x02
#define F_SEAL_GROW_ 0x04
#define F_SEAL_WRITE_ 0x08
#define F_SEAL_FUTURE_WRITE_ 0x10
#define F_SEAL_EXEC_ 0x20
#define F_ALL_SEALS_ 0x3f
int tmpfs_get_seals(struct fd *fd);
// A new open of the regular file fd is open on, for one that has no name (a
// memfd, a deleted file). NULL if fd is not such a file.
struct fd *tmpfs_reopen(struct fd *fd, int flags);
// Gives the file fd is open on, which has no name, the name dst on its mount:
// ENOENT unless it was made with O_TMPFILE and may have one.
int tmpfs_link_open(struct fd *fd, const char *dst);
bool tmpfs_is_nameless(struct fd *fd);
// The inotify group of a descriptor, NULL for any other one.
struct fsnotify_group *inotify_group(struct fd *fd);
extern const struct fs_ops fusefs;
// Makes a file system type known to mount(2) by name. A type registered with
// FS_APP_ONLY is refused (EPERM) when a guest program names it: only the app
// mounts it, through do_mount. fs_register sets FS_APP_ONLY for the types
// whose mount asks the user for a host folder ("ios", "ios-unsafe").
#define FS_APP_ONLY (1 << 0)
void fs_register_flags(const struct fs_ops *fs, unsigned flags);
void fs_register(const struct fs_ops *fs);

#endif
