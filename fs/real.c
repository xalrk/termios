#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/xattr.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#ifdef __APPLE__
#include <sys/attr.h>
#endif
#include <stdatomic.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <linux/openat2.h>
#endif

#include "debug.h"
#include "kernel/errno.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/real.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#include "fs/tty.h"
#include "platform/platform.h"
#include "util/fchdir.h"

int realfs_getpath(struct fd *fd, char *buf);

static int open_flags_real_from_fake(int flags) {
    int real_flags = 0;
    if (flags & O_RDONLY_) real_flags |= O_RDONLY;
    if (flags & O_WRONLY_) real_flags |= O_WRONLY;
    if (flags & O_RDWR_) real_flags |= O_RDWR;
    if (flags & O_CREAT_) real_flags |= O_CREAT;
    if (flags & O_EXCL_) real_flags |= O_EXCL;
    if (flags & O_TRUNC_) real_flags |= O_TRUNC;
    if (flags & O_APPEND_) real_flags |= O_APPEND;
    if (flags & O_NONBLOCK_) real_flags |= O_NONBLOCK;
    if (flags & O_NOFOLLOW_) real_flags |= O_NOFOLLOW;
    /* O_DIRECTORY is deliberately not forwarded: generic_openat() already
     * enforces ENOTDIR against the guest's view of the type, and Darwin's
     * open() has no O_DIRECTORY. O_PATH/O_DIRECT have no Darwin equivalent
     * either (F_NOCACHE is the closest to O_DIRECT and is advisory), so they
     * stay guest-side only. */
    return real_flags;
}

static int open_flags_fake_from_real(int flags) {
    int fake_flags = 0;
    if (flags & O_RDONLY) fake_flags |= O_RDONLY_;
    if (flags & O_WRONLY) fake_flags |= O_WRONLY_;
    if (flags & O_RDWR) fake_flags |= O_RDWR_;
    if (flags & O_CREAT) fake_flags |= O_CREAT_;
    if (flags & O_EXCL) fake_flags |= O_EXCL_;
    if (flags & O_TRUNC) fake_flags |= O_TRUNC_;
    if (flags & O_APPEND) fake_flags |= O_APPEND_;
    if (flags & O_NONBLOCK) fake_flags |= O_NONBLOCK_;
    if (flags & O_NOFOLLOW) fake_flags |= O_NOFOLLOW_;
    return fake_flags;
}

// Map well-known /dev paths to device numbers. Returns 0 if not recognized.
static dev_t_ realfs_devnum_for_path(const char *path) {
    if (strncmp(path, "/dev/", 5) != 0)
        return 0;
    const char *devname = path + 5;
    if (strcmp(devname, "null") == 0)
        return dev_make(MEM_MAJOR, DEV_NULL_MINOR);
    if (strcmp(devname, "zero") == 0)
        return dev_make(MEM_MAJOR, DEV_ZERO_MINOR);
    if (strcmp(devname, "full") == 0)
        return dev_make(MEM_MAJOR, DEV_FULL_MINOR);
    if (strcmp(devname, "random") == 0)
        return dev_make(MEM_MAJOR, DEV_RANDOM_MINOR);
    if (strcmp(devname, "urandom") == 0)
        return dev_make(MEM_MAJOR, DEV_URANDOM_MINOR);
    if (strcmp(devname, "tty") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_TTY_MINOR);
    if (strcmp(devname, "console") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_CONSOLE_MINOR);
    if (strcmp(devname, "ptmx") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_PTMX_MINOR);
    return 0;
}

// --- Host symbolic links ---
//
// The guest path walk resolves symbolic links itself (fs/path.c), so the host
// never has to follow one: a fakefs stores the guest's links as rows in its
// database and plain files on the host. Every path is therefore opened without
// following any host link, on every mount: a link swapped in after the guest
// walk (a rename race), a link that came with a shared folder, or a mount
// point's own link in data/ fails with ELOOP instead of leading out of the
// tree. On a fakefs a path inside a Files-folder (bind) mount starts at that
// mount's host folder (fakefs_bind_root), whose own path is the one link that
// is followed; until the mount is registered its link in data/ leads nowhere.

struct realfs_at {
    int dirfd;        // the directory that holds the last component
    const char *leaf; // the last component, relative to dirfd
    int owned;        // dirfd when this call opened it, else -1
    char buffer[MAX_PATH];
};

static void realfs_at_done_(struct realfs_at *at) {
    if (at->owned >= 0)
        close(at->owned);
    at->owned = -1;
}

static bool realfs_strict(struct mount *mount) {
    return mount->fs != &fakefs;
}

// Opens dir below base one component at a time with O_NOFOLLOW. dir is
// modified. Returns the descriptor or a negative errno.
static int realfs_open_dir_walk(int base, char *dir) {
    int fd = base, owned = -1;
    char *component = dir;
    for (;;) {
        char *slash = strchr(component, '/');
        if (slash != NULL)
            *slash = '\0';
        if (component[0] != '\0') {
            int next = openat(fd, component, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0) {
                int err = errno_map();
                // Linux reports a link here as ENOTDIR (O_DIRECTORY wins);
                // report it as a link, as Darwin does.
                struct stat info;
                if (err == _ENOTDIR && fstatat(fd, component, &info, AT_SYMLINK_NOFOLLOW) == 0 &&
                        S_ISLNK(info.st_mode))
                    err = _ELOOP;
                if (owned >= 0)
                    close(owned);
                return err;
            }
            if (owned >= 0)
                close(owned);
            fd = owned = next;
        }
        if (slash == NULL)
            break;
        component = slash + 1;
    }
    return owned >= 0 ? owned : openat(base, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

// The same in one host call where the host can refuse every link on a path:
// openat2(RESOLVE_NO_SYMLINKS) on Linux, O_NOFOLLOW_ANY on Darwin. Falls back
// to the walk where neither is available.
static int realfs_open_dir(int base, char *dir) {
#if defined(__linux__) && defined(SYS_openat2)
    static atomic_bool no_openat2;
    if (!atomic_load_explicit(&no_openat2, memory_order_relaxed)) {
        struct open_how how = {
            .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
            .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_BENEATH,
        };
        int fd = (int) syscall(SYS_openat2, base, dir, &how, sizeof(how));
        if (fd >= 0)
            return fd;
        if (errno != ENOSYS && errno != EPERM && errno != E2BIG)
            return errno_map();
        atomic_store_explicit(&no_openat2, true, memory_order_relaxed);
    }
#elif defined(O_NOFOLLOW_ANY)
    static atomic_bool no_nofollow_any;
    if (!atomic_load_explicit(&no_nofollow_any, memory_order_relaxed)) {
        int fd = openat(base, dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY);
        if (fd >= 0)
            return fd;
        // Darwin takes at most 1024 bytes at once, and the guest's paths may
        // have 4096: a longer one is walked.
        if (errno != EINVAL && errno != ENAMETOOLONG)
            return errno_map();
        if (errno == EINVAL)
            atomic_store_explicit(&no_nofollow_any, true, memory_order_relaxed);
    }
#endif
    return realfs_open_dir_walk(base, dir);
}

// Finds the directory that holds the last component of path below the
// mount's root, without following a host link on the way. Returns 0 or a
// negative errno; call realfs_at_done after.
static int realfs_at(struct mount *mount, const char *path, struct realfs_at *at) {
    path = fix_path(path);
    at->dirfd = mount->root_fd;
    at->owned = -1;
    char rest[MAX_PATH];
    if (!realfs_strict(mount)) {
        int root;
        if (fakefs_bind_root(path, &root, rest, sizeof(rest))) {
            if (root < 0)
                return root;
            at->dirfd = at->owned = root;
            path = rest;
        }
    }
    size_t length = strlen(path);
    if (length >= sizeof(at->buffer)) {
        realfs_at_done_(at);
        return _ENAMETOOLONG;
    }
    memcpy(at->buffer, path, length + 1);
    char *slash = strrchr(at->buffer, '/');
    if (slash == NULL) {
        at->leaf = at->buffer[0] != '\0' ? at->buffer : ".";
        return 0;
    }
    *slash = '\0';
    at->leaf = slash[1] != '\0' ? slash + 1 : ".";
    if (at->buffer[0] == '\0')
        return 0;
    int dir = realfs_open_dir(at->dirfd, at->buffer);
    realfs_at_done_(at);
    if (dir < 0)
        return dir;
    at->dirfd = at->owned = dir;
    return 0;
}

static void realfs_at_done(struct realfs_at *at) {
    realfs_at_done_(at);
}

// Whether a path is below the mount's own directory, not in a shared folder.
static bool realfs_direct(struct mount *mount, const char *path) {
    char host[PATH_MAX];
    return realfs_strict(mount) || !fakefs_bind_mount_translate_path(path, host, sizeof(host));
}

// Opens a path below the mount's root in one host call, which refuses every
// link on it as the walk does. Returns the descriptor, an errno, or
// ASK_THE_WALK when the host cannot do it that way or gives an answer that
// may be about the way: nothing has been opened or made then.
#define ASK_THE_WALK INT_MIN
static int realfs_open_direct(struct mount *mount, const char *path, int real_flags, int mode) {
    if (!realfs_direct(mount, path))
        return ASK_THE_WALK;
    path = fix_path(path);
#if defined(__linux__) && defined(SYS_openat2)
    static atomic_bool no_openat2;
    if (atomic_load_explicit(&no_openat2, memory_order_relaxed))
        return ASK_THE_WALK;
    struct open_how how = {
        .flags = (unsigned) (real_flags | O_NOFOLLOW),
        .mode = real_flags & O_CREAT ? mode & 07777 : 0,
        .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_BENEATH,
    };
    int fd = (int) syscall(SYS_openat2, mount->root_fd, path, &how, sizeof(how));
    if (fd >= 0)
        return fd;
    if (errno == ENOSYS)
        atomic_store_explicit(&no_openat2, true, memory_order_relaxed);
    if (errno == ENOSYS || errno == EINVAL || errno == EPERM || errno == E2BIG || errno == EAGAIN)
        return ASK_THE_WALK;
    return errno_map();
#elif defined(O_NOFOLLOW_ANY)
    int fd = openat(mount->root_fd, path, (real_flags & ~O_NOFOLLOW) | O_NOFOLLOW_ANY, mode);
    if (fd >= 0)
        return fd;
    // The host's longest path is shorter than the guest's.
    if (errno == EINVAL || errno == ENAMETOOLONG)
        return ASK_THE_WALK;
    return errno_map();
#else
    return ASK_THE_WALK;
#endif
}

// Of the file realfs_lstat found last in this thread, where it was wanted.
static __thread struct {
    ino_t inode;
    struct timespec time;
} last_birth;

static void note_birth(const struct stat *st, int dir, const char *name) {
    last_birth.inode = 0;
    if (stat_wants_btime && platform_birth_time(st, dir, name, &last_birth.time))
        last_birth.inode = st->st_ino;
}

void realfs_birth_time(struct statbuf *to, const struct stat *host, int fd) {
    if (!stat_wants_btime)
        return;
    if (fd >= 0)
        note_birth(host, fd, NULL);
    if (last_birth.inode == 0 || last_birth.inode != host->st_ino)
        return;
    to->has_btime = true;
    to->btime = last_birth.time.tv_sec;
    to->btime_nsec = (dword_t) last_birth.time.tv_nsec;
}

// fstatat of a path below the mount's root, without following a link: in one
// host call where the host can refuse the links on the way (Darwin).
static int realfs_lstat(struct mount *mount, const char *path, struct stat *st) {
#if defined(__APPLE__) && defined(AT_SYMLINK_NOFOLLOW_ANY)
    static atomic_bool no_nofollow_any;
    if (!atomic_load_explicit(&no_nofollow_any, memory_order_relaxed) && realfs_direct(mount, path)) {
        if (fstatat(mount->root_fd, fix_path(path), st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY) == 0) {
            note_birth(st, -1, NULL);
            return 0;
        }
        if (errno == EINVAL)
            atomic_store_explicit(&no_nofollow_any, true, memory_order_relaxed);
        // A link at the end is what is asked about: the walk tells.
        else if (errno != ELOOP && errno != ENAMETOOLONG)
            return errno_map();
    }
#endif
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    if (fstatat(at.dirfd, at.leaf, st, AT_SYMLINK_NOFOLLOW) < 0)
        err = errno_map();
    else
        note_birth(st, at.dirfd, at.leaf);
    realfs_at_done(&at);
    return err;
}

int realfs_host_openat(struct mount *mount, const char *path, int real_flags, int mode) {
    int direct = realfs_open_direct(mount, path, real_flags, mode);
    if (direct != ASK_THE_WALK)
        return direct;
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    int fd = openat(at.dirfd, at.leaf, real_flags | O_NOFOLLOW, mode);
    int res = fd < 0 ? errno_map() : fd;
    realfs_at_done(&at);
    return res;
}

// a and b name the same path, also when one has Darwin's /private prefix on
// /var or /tmp and the other does not.
static bool same_host_path(const char *a, const char *b) {
    if (strcmp(a, b) == 0)
        return true;
    if (strncmp(a, "/private/", 9) == 0 && strcmp(a + 8, b) == 0)
        return true;
    return strncmp(b, "/private/", 9) == 0 && strcmp(b + 8, a) == 0;
}

int realfs_contained_host_path(struct mount *mount, const char *path, char *out, size_t size) {
    char expected[MAX_PATH];
    if (realfs_strict(mount)) {
        size_t source = strlen(mount->source);
        while (source > 0 && mount->source[source - 1] == '/')
            source--;
        const char *rest = fix_path(path);
        int n = snprintf(expected, sizeof(expected), "%.*s/%s", (int) source, mount->source,
                strcmp(rest, ".") == 0 ? "" : rest);
        if (n < 0 || (size_t) n >= sizeof(expected))
            return _ENAMETOOLONG;
    } else if (!fakefs_bind_mount_translate_path(path, expected, sizeof(expected))) {
        const char *rest = fix_path(path);
        int n = snprintf(expected, sizeof(expected), "%s/%s", mount->source, strcmp(rest, ".") == 0 ? "" : rest);
        if (n < 0 || (size_t) n >= sizeof(expected))
            return _ENAMETOOLONG;
    } else if (expected[0] == '\0') {
        return _ENAMETOOLONG;
    }
    size_t length = strlen(expected);
    while (length > 1 && expected[length - 1] == '/')
        expected[--length] = '\0';
#if defined(O_PATH)
    int flags = O_PATH | O_CLOEXEC;
#elif defined(O_EVTONLY)
    int flags = O_EVTONLY | O_NONBLOCK | O_CLOEXEC;
#else
    int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
#endif
    int fd = realfs_host_openat(mount, path, flags, 0);
    if (fd < 0)
        return fd;
    char actual[MAX_PATH];
    struct stat info;
    int err = fstat(fd, &info) < 0 ? errno_map() : S_ISLNK(info.st_mode) ? _ELOOP : 0;
    if (err == 0 && platform_fd_get_path(fd, actual, sizeof(actual)) < 0)
        err = _ENAMETOOLONG;
    close(fd);
    if (err < 0)
        return err;
    if (!same_host_path(actual, expected))
        return _EXDEV;
    if (strlen(actual) >= size)
        return _ENAMETOOLONG;
    strcpy(out, actual);
    return 0;
}

int realfs_host_lstat(struct mount *mount, const char *path, struct stat *st) {
    return realfs_lstat(mount, path, st);
}

void realfs_clear_nonblock(int real_fd) {
    int real_flags = fcntl(real_fd, F_GETFL);
    if (real_flags >= 0 && (real_flags & O_NONBLOCK))
        fcntl(real_fd, F_SETFL, real_flags & ~O_NONBLOCK);
}

struct fd *realfs_open(struct mount *mount, const char *path, int flags, int mode) {
    int real_flags = open_flags_real_from_fake(flags);
    // Opening a FIFO for reading waits for a writer. Linux fails an
    // O_DIRECTORY open of a FIFO with ENOTDIR, and an O_PATH open does not
    // open the FIFO at all, so neither may wait in the host's open().
    bool no_wait = (flags & (O_DIRECTORY_ | O_PATH_)) && !(flags & O_NONBLOCK_);
    if (no_wait)
        real_flags |= O_NONBLOCK;
#if defined(__linux__)
#ifndef O_PATH
#define O_PATH 010000000 // the build does not define _GNU_SOURCE
#endif
    // The host's O_PATH opens a link itself under O_NOFOLLOW. Fakefs keeps
    // links as regular files, so only realfs mounts need it.
    if ((flags & O_PATH_) && mount->fs == &realfs)
        real_flags |= O_PATH;
#endif
    // Allocate before O_CREAT/O_TRUNC can change the backing filesystem.
    struct fd *fd = fd_create(&realfs_fdops);
    if (fd == NULL)
        return ERR_PTR(_ENOMEM);
    int fd_no = realfs_host_openat(mount, path, real_flags, mode);
    if (fd_no < 0) {
        free(fd);
        return ERR_PTR(fd_no);
    }
#ifdef __APPLE__
    // Linux makes no file where a folder is; Darwin opens the folder.
    struct stat opened;
    if (flags & O_CREAT_ && fstat(fd_no, &opened) == 0 && S_ISDIR(opened.st_mode)) {
        close(fd_no);
        free(fd);
        return ERR_PTR(_EISDIR);
    }
#endif
    // F_GETFL reads the host's flags: drop the O_NONBLOCK added above.
    if (no_wait)
        realfs_clear_nonblock(fd_no);
    fd->real_fd = fd_no;
    fd->dir = NULL;
    return fd;
}

static void realfs_closedir(struct fd *fd);

int realfs_close(struct fd *fd) {
    realfs_closedir(fd);
    int err = close(fd->real_fd);
    if (err < 0)
        return errno_map();
    return 0;
}

static void copy_stat(struct statbuf *fake_stat, struct stat *real_stat, int fd) {
    fake_stat->dev = dev_fake_from_real(real_stat->st_dev);
    fake_stat->inode = real_stat->st_ino;
    fake_stat->mode = real_stat->st_mode;
    fake_stat->nlink = real_stat->st_nlink;
#ifdef __APPLE__
    // Darwin counts the files in a folder too. 1 is what Linux file systems
    // say that do not count: find and others take the number for the folders.
    if (S_ISDIR(real_stat->st_mode))
        fake_stat->nlink = 1;
#endif
    fake_stat->uid = real_stat->st_uid;
    fake_stat->gid = real_stat->st_gid;
    fake_stat->rdev = dev_fake_from_real(real_stat->st_rdev);
    fake_stat->size = real_stat->st_size;
    fake_stat->blksize = real_stat->st_blksize;
    fake_stat->blocks = real_stat->st_blocks;
    fake_stat->atime = platform_stat_atime_sec(real_stat);
    fake_stat->mtime = platform_stat_mtime_sec(real_stat);
    fake_stat->ctime = platform_stat_ctime_sec(real_stat);
    fake_stat->atime_nsec = platform_stat_atime_nsec(real_stat);
    fake_stat->mtime_nsec = platform_stat_mtime_nsec(real_stat);
    fake_stat->ctime_nsec = platform_stat_ctime_nsec(real_stat);
    realfs_birth_time(fake_stat, real_stat, fd);
}

int realfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    struct stat real_stat;
    int err = realfs_lstat(mount, path, &real_stat);
    if (err < 0)
        return err;
    copy_stat(fake_stat, &real_stat, -1);
    // Override mode/rdev for well-known device paths backed by placeholder files
    dev_t_ devnum = realfs_devnum_for_path(path);
    if (devnum != 0) {
        fake_stat->mode = S_IFCHR | 0666;
        fake_stat->rdev = devnum;
    }
    return 0;
}

int realfs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    struct stat real_stat;
    if (fstat(fd->real_fd, &real_stat) < 0)
        return errno_map();
    copy_stat(fake_stat, &real_stat, fd->real_fd);
#ifdef __APPLE__
    if (S_ISDIR(real_stat.st_mode) && realfs_dir_gone(fd))
        fake_stat->nlink = 0;
#endif

    // For fakefs/rootfs images we often ship placeholder regular files under
    // /dev rather than real device nodes. Preserve the Linux-visible device
    // semantics by reclassifying well-known device paths on fstat(), just like
    // realfs_stat() already does for path-based lookup.
    char path[MAX_PATH];
    if (fd->mount != NULL && realfs_getpath(fd, path) == 0) {
        dev_t_ devnum = realfs_devnum_for_path(path);
        if (devnum != 0) {
            fake_stat->mode = S_IFCHR | 0666;
            fake_stat->rdev = devnum;
        }
    }
    return 0;
}

bool realfs_should_surface_eintr(void) {
    if (current->group->doing_group_exit)
        return true;
    if (current->sighand != NULL) {
        lock(&current->sighand->lock);
        bool pending = task_signal_pending(current);
        unlock(&current->sighand->lock);
        if (pending)
            return true;
    }
    return false;
}

ssize_t realfs_read(struct fd *fd, void *buf, size_t bufsize) {
    ssize_t res;
    do {
        res = read(fd->real_fd, buf, bufsize);
    } while (res < 0 && errno == EINTR && !realfs_should_surface_eintr());
    if (res < 0)
        return errno_map();
    return res;
}

ssize_t realfs_write(struct fd *fd, const void *buf, size_t bufsize) {
    ssize_t res;
    do {
        res = write(fd->real_fd, buf, bufsize);
    } while (res < 0 && errno == EINTR && !realfs_should_surface_eintr());
    if (res < 0)
        return errno_map();
    return res;
}

ssize_t realfs_pread(struct fd *fd, void *buf, size_t bufsize, off_t off) {
    ssize_t res;
    do {
        res = pread(fd->real_fd, buf, bufsize, off);
    } while (res < 0 && errno == EINTR);
    if (res < 0)
        return errno_map();
    return res;
}

#ifdef __APPLE__
bool realfs_appends(struct fd *fd) {
    if (fd->ops->pwrite != realfs_pwrite || !S_ISREG(fd->type))
        return false;
    int flags = fcntl(fd->real_fd, F_GETFL);
    return flags >= 0 && flags & O_APPEND;
}

ssize_t realfs_append(struct fd *fd, const void *buf, size_t bufsize) {
    off_t position = lseek(fd->real_fd, 0, SEEK_CUR);
    if (position < 0)
        return errno_map();
    ssize_t res = realfs_write(fd, buf, bufsize);
    lseek(fd->real_fd, position, SEEK_SET);
    return res;
}
#endif

ssize_t realfs_pwrite(struct fd *fd, const void *buf, size_t bufsize, off_t off) {
    ssize_t res;
    do {
        res = pwrite(fd->real_fd, buf, bufsize, off);
    } while (res < 0 && errno == EINTR);
    if (res < 0)
        return errno_map();
    return res;
}

// Where a folder is read. Darwin's telldir keeps a record for every call and
// looks through all of them each time, and its seekdir reads a part of the
// folder again and counts entries in it, so it leaves some out when files have
// been removed since: rm -r then failed on a large folder. So a Darwin host is
// only read forwards. A position is the number of entries before it, and the
// step back that getdents takes gives the last entry again.
struct realfs_dir {
    lock_t lock;
    DIR *host;
    unsigned long at;
    bool again; // the next entry is last
    bool have_last;
    struct dir_entry last;
};

static struct realfs_dir *realfs_opendir(struct fd *fd) {
    struct realfs_dir *dir = __atomic_load_n(&fd->dir, __ATOMIC_ACQUIRE);
    if (dir != NULL)
        return dir;
    dir = calloc(1, sizeof(*dir));
    if (dir == NULL)
        return NULL;
    int dirfd = dup(fd->real_fd);
    if (dirfd >= 0) {
        dir->host = fdopendir(dirfd);
        if (dir->host == NULL)
            close(dirfd);
    }
    if (dir->host == NULL) {
        free(dir);
        return NULL;
    }
    lock_init(&dir->lock);
    // Another thread may read the folder for the first time as well.
    struct realfs_dir *first = NULL;
    if (!__atomic_compare_exchange_n(&fd->dir, &first, dir, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        closedir(dir->host);
        free(dir);
        return first;
    }
    return dir;
}

static void realfs_closedir(struct fd *fd) {
    if (fd->dir == NULL)
        return;
    closedir(fd->dir->host);
    pthread_mutex_destroy(&fd->dir->lock.m);
    free(fd->dir);
}

// Called with the lock.
static int realfs_dir_next(struct realfs_dir *dir, struct dir_entry *entry) {
    // Darwin filenames (APFS/HFS+) can be up to 255 UTF-16 units, which in
    // UTF-8 may exceed Linux NAME_MAX (255 bytes). An unchecked strcpy into
    // entry->name[NAME_MAX + 1] smashes the caller's stack-allocated
    // dir_entry (see sys_getdents64 in fs/dir.c) and trips __stack_chk_fail.
    // Skip any entry whose name doesn't fit so the guest can continue walking.
    for (;;) {
        errno = 0;
        struct dirent *dirent = readdir(dir->host);
        if (dirent == NULL) {
            if (errno != 0)
                return errno_map();
            return 0;
        }
        size_t namelen = strlen(dirent->d_name);
        if (namelen > NAME_MAX) {
            FIXME("realfs_readdir: skipping entry with name longer than NAME_MAX (%zu bytes)", namelen);
            continue;
        }
        entry->inode = dirent->d_ino;
        entry->type = dirent->d_type;
        memcpy(entry->name, dirent->d_name, namelen + 1);
        return 1;
    }
}

int realfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct realfs_dir *dir = realfs_opendir(fd);
    if (dir == NULL)
        return _EIO;
    int res = 1;
    lock(&dir->lock);
#if defined(__APPLE__)
    if (dir->again) {
        *entry = dir->last;
    } else {
        res = realfs_dir_next(dir, entry);
        if (res > 0) {
            dir->last = *entry;
            dir->have_last = true;
        }
    }
    if (res > 0) {
        dir->again = false;
        dir->at++;
    }
#else
    res = realfs_dir_next(dir, entry);
#endif
    unlock(&dir->lock);
    return res;
}

unsigned long realfs_telldir(struct fd *fd) {
    struct realfs_dir *dir = realfs_opendir(fd);
    if (dir == NULL)
        return 0;
    lock(&dir->lock);
#if defined(__APPLE__)
    unsigned long at = dir->at;
#else
    unsigned long at = telldir(dir->host);
#endif
    unlock(&dir->lock);
    return at;
}

void realfs_seekdir(struct fd *fd, unsigned long ptr) {
    struct realfs_dir *dir = realfs_opendir(fd);
    if (dir == NULL)
        return;
    lock(&dir->lock);
#if defined(__APPLE__)
    if (ptr != 0 && ptr == dir->at - 1 && dir->have_last && !dir->again) {
        dir->again = true;
        dir->at = ptr;
    } else if (ptr == 0 || ptr != dir->at) {
        // From the start, which also shows what is new in the folder.
        rewinddir(dir->host);
        dir->at = 0;
        dir->again = dir->have_last = false;
        struct dir_entry entry;
        while (dir->at < ptr && realfs_dir_next(dir, &entry) > 0)
            dir->at++;
    }
#else
    seekdir(dir->host, ptr);
#endif
    unlock(&dir->lock);
}

off_t realfs_lseek(struct fd *fd, off_t offset, int whence) {
    if (whence == LSEEK_SET && (fd->dir != NULL || S_ISDIR(fd->type))) {
        realfs_seekdir(fd, offset);
        return offset;
    }

    if (whence == LSEEK_SET)
        whence = SEEK_SET;
    else if (whence == LSEEK_CUR)
        whence = SEEK_CUR;
    else if (whence == LSEEK_END)
        whence = SEEK_END;
#if defined(__linux__)
    else if ((whence == LSEEK_DATA || whence == LSEEK_HOLE) && fd->dir == NULL)
        ; // the host's own numbers
#elif defined(SEEK_DATA) && defined(SEEK_HOLE)
    else if (whence == LSEEK_DATA && fd->dir == NULL)
        whence = SEEK_DATA;
    else if (whence == LSEEK_HOLE && fd->dir == NULL)
        whence = SEEK_HOLE;
#endif
    else
        return _EINVAL;
#if defined(__APPLE__)
    if (offset < 0 && (whence == SEEK_DATA || whence == SEEK_HOLE))
        return _ENXIO; // EINVAL there
#endif
    off_t res = lseek(fd->real_fd, offset, whence);
    if (res < 0)
        return errno_map();
    return res;
}

#if defined(__APPLE__)
// Whether fd is a TCP socket that is not connected, nor about to be, and does
// not listen.
static bool sock_is_closed_tcp(struct fd *fd) {
    if (fd->ops != &socket_fdops || fd->socket.type != SOCK_STREAM_ || fd->socket.domain == AF_LOCAL_ ||
            fd->socket.connecting || fd->socket.connection_seen)
        return false;
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer), size = sizeof(int);
    if (getpeername(fd->real_fd, (struct sockaddr *) &peer, &len) == 0) {
        fd->socket.connection_seen = true; // asked once
        return false;
    }
    int listens = 0;
    return getsockopt(fd->real_fd, SOL_SOCKET, SO_ACCEPTCONN, &listens, &size) < 0 || !listens;
}
static int realfs_poll_host(struct fd *fd);

int realfs_poll(struct fd *fd) {
    int types = realfs_poll_host(fd);
    // This host says little of such a socket, and not always the same. On
    // Linux calls on it do not wait, whatever else there is to tell.
    if (sock_is_closed_tcp(fd))
        types |= POLLOUT | POLLHUP;
    return types;
}

static int realfs_poll_host(struct fd *fd) {
#else
int realfs_poll(struct fd *fd) {
#endif
    // Linux poll/select report regular files and directories ready for both
    // directions regardless of open access mode or EOF. No host registration
    // is needed; read/write themselves still enforce mode and file semantics.
    if (fd->type == S_IFREG || fd->type == S_IFDIR)
        return POLLIN | POLLOUT;
    struct pollfd p = {.fd = fd->real_fd, .events = POLLPRI};
    // prevent POLLNVAL
    int flags = fcntl(fd->real_fd, F_GETFL, 0);
    if ((flags & O_ACCMODE) != O_WRONLY)
        p.events |= POLLIN;
    if ((flags & O_ACCMODE) != O_RDONLY)
        p.events |= POLLOUT;
#if defined(__linux__)
#ifndef POLLRDHUP
#define POLLRDHUP 0x2000 // the build does not define _GNU_SOURCE
#endif
    p.events |= POLLRDHUP;
#endif
    if (poll(&p, 1, 0) <= 0)
        return 0;

#if defined(__APPLE__)
    // this is the "WTF is apple smoking" section

    // https://github.com/apple/darwin-xnu/blob/a449c6a3b8014d9406c2ddbdc81795da24aa7443/bsd/kern/sys_generic.c#L1856
    if (p.revents & POLLHUP && fd->ops == &socket_fdops) {
        // Either direction of a socket that has ended is a hang-up here. On
        // Linux it is one once both have; until then the end of what the peer
        // sends is POLLRDHUP, and the end of what we send is room to write.
        struct pollfd in = {.fd = fd->real_fd, .events = POLLIN}, out = {.fd = fd->real_fd, .events = POLLOUT};
        poll(&in, 1, 0);
        poll(&out, 1, 0);
        p.revents &= ~(POLLHUP | POLLOUT);
        if (in.revents & POLLHUP)
            p.revents |= POLLIN | 0x2000; // POLL_RDHUP (fs/poll.h)
        if (out.revents & (POLLHUP | POLLOUT))
            p.revents |= POLLOUT;
        if (in.revents & out.revents & POLLHUP)
            p.revents |= POLLHUP;
        if (p.revents & POLLHUP && atomic_load(&fd->socket.peer_reset))
            p.revents |= POLLERR;
    } else if (p.revents & POLLHUP) {
        p.revents |= POLLOUT;
    }
    // The error of a datagram socket, such as a server that has gone, is only
    // something to read here. A look at it leaves it for the next call.
    if (p.revents & POLLIN && fd->ops == &socket_fdops && fd->socket.type == SOCK_DGRAM_ &&
            fd->socket.domain != AF_LOCAL_) {
        int avail;
        char byte;
        if (ioctl(fd->real_fd, FIONREAD, &avail) == 0 && avail == 0 &&
                recv(fd->real_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) < 0 &&
                errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            p.revents = (p.revents & ~POLLIN) | POLLERR;
    }
    // A connection that could not be made is only POLLHUP here. Linux adds
    // the error, which is what programs look for, and that calls do not wait.
    if (fd->ops == &socket_fdops && fd->socket.connecting) {
        struct sockaddr_storage peer;
        socklen_t len = sizeof(peer);
        if (!(p.revents & POLLHUP))
            fd->socket.connection_seen |= (p.revents & POLLOUT) != 0;
        else if (!fd->socket.connection_seen && getpeername(fd->real_fd, (struct sockaddr *) &peer, &len) < 0)
            p.revents |= POLLERR | POLLIN | POLLOUT;
    }
    // An empty pipe whose writers are gone is POLLIN|POLLHUP here but only
    // POLLHUP on Linux. CoreCLR's PAL worker waits for exactly that bare
    // POLLHUP at shutdown; given POLLIN it spun in ppoll until the 2 s
    // shutdown timeout, on every .NET process exit.
    if ((p.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP)) {
        struct stat st;
        int avail;
        if (fstat(fd->real_fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
                ioctl(fd->real_fd, FIONREAD, &avail) == 0 && avail == 0)
            p.revents &= ~POLLIN;
    }
    // apparently you can sometimes get POLLPRI on a pipe??? please ignore how much of a mess this condition is
    if (is_adhoc_fd(fd) && S_ISFIFO(fd->stat.mode))
        p.revents &= ~POLLPRI;

    if (p.revents & POLLNVAL) {
        printk("pollnval %d flags %d events %d revents %d\n", fd->real_fd, flags, p.events, p.revents);
        // Darwin poll can report POLLNVAL for broad event masks without
        // telling us which individual readiness bits are still meaningful.
        // Ask for each event class separately and ignore POLLNVAL noise.
        // This is no longer atomic, but it preserves useful readiness bits.
        int events = 0;
        static const int pollbits[] = {POLLIN, POLLOUT, POLLPRI};
        for (unsigned i = 0; i < sizeof(pollbits)/sizeof(pollbits[0]); i++) {
            p.events = pollbits[i];
            if (poll(&p, 1, 0) > 0 && !(p.revents & POLLNVAL))
                events |= p.revents;
        }
        assert(!(events & POLLNVAL));
        return events;
    }
#endif

    assert(!(p.revents & POLLNVAL));
    return p.revents;
}

int realfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    int mmap_flags = 0;
    if (flags & MMAP_PRIVATE) mmap_flags |= MAP_PRIVATE;
    if (flags & MMAP_SHARED) mmap_flags |= MAP_SHARED;
    // Without access the host pages have none either (mprotect opens them).
    int mmap_prot = prot & P_RWX ? PROT_READ : PROT_NONE;
    if (prot & P_WRITE) mmap_prot |= PROT_WRITE;

    off_t real_offset = (offset / real_page_size) * real_page_size;
    off_t correction = offset - real_offset;
    size_t map_size = (pages * PAGE_SIZE) + correction;

    struct stat st;
    int have_stat = (fstat(fd->real_fd, &st) == 0);

    // Check if the mapping extends beyond the file size.
    if (have_stat && (off_t)(real_offset + map_size) > st.st_size) {
        // The host kernel handles beyond-EOF correctly: shared writes within
        // the file are flushed on munmap, and the zero-filled region between
        // file end and page boundary is discarded. This is what apk needs
        // for its posix_fallocate + mmap(MAP_SHARED) extraction pattern.
        // We must NOT extend the file via ftruncate, because apk doesn't
        // truncate it back, leaving trailing null bytes that corrupt files.
        // Private and read-only shared mappings too: a database (bbolt,
        // LMDB) maps more than its file and grows the file with write(2)
        // afterwards; the mapping must then show the new pages, as on Linux,
        // not anonymous zeros. A page still past the end faults on the host
        // and the guest gets SIGBUS (kernel/calls.c), as on Linux; the app
        // recovers the host fault as the command-line build does
        // (platform/native_fault*.c).
        {
            char *memory = mmap(NULL, map_size,
                    mmap_prot, mmap_flags, fd->real_fd, real_offset);
            if (memory != MAP_FAILED) {
                int err = pt_map(mem, start, pages, memory, correction, prot);
                if (err < 0)
                    munmap(memory, map_size);
                return err;
            }
            // A file opened without write access cannot be mapped shared
            // and writable: EACCES, as on Linux, not a private copy.
            if (errno == EACCES)
                return _EACCES;
            // mmap failed — fall through to anonymous path
        }

        // Create anonymous backing for the full range (zeros for BSS)
        char *memory = mmap(NULL, map_size,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return _ENOMEM;
        size_t file_bytes = 0;
        if (st.st_size > real_offset)
            file_bytes = st.st_size - real_offset;
        if (file_bytes > map_size)
            file_bytes = map_size;
        size_t file_map_size = (file_bytes / real_page_size) * real_page_size;
        if (file_map_size > 0) {
            char *file_map = mmap(memory, file_map_size,
                    mmap_prot, mmap_flags | MAP_FIXED, fd->real_fd, real_offset);
            if (file_map == MAP_FAILED)
                file_map_size = 0;
        }
        if (file_map_size < file_bytes) {
            size_t remaining = file_bytes - file_map_size;
            size_t total_read = 0;
            while (total_read < remaining) {
                ssize_t n = pread(fd->real_fd, memory + file_map_size + total_read,
                                  remaining - total_read,
                                  real_offset + file_map_size + total_read);
                if (n <= 0) break;
                total_read += n;
            }
        }
        if (!(mmap_prot & PROT_WRITE) && file_map_size < map_size)
            mprotect(memory + file_map_size, map_size - file_map_size, mmap_prot);

        // Past the end of the file the backing is anonymous, also under a
        // shared mapping: a written page is charged (P_PRIVATE_COPY).
        return pt_map(mem, start, pages, memory, correction, prot | P_PRIVATE_COPY);
    }

    char *memory = mmap(NULL, map_size,
            mmap_prot, mmap_flags, fd->real_fd, real_offset);
    if (memory == MAP_FAILED)
        return errno == EACCES ? _EACCES : _ENOMEM;

    return pt_map(mem, start, pages, memory, correction, prot);
}

ssize_t realfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    ssize_t size = readlinkat(at.dirfd, at.leaf, buf, bufsize);
    if (size < 0)
        size = errno_map();
    realfs_at_done(&at);
    return size;
}

#ifdef __APPLE__
// The host's path of an open file. Darwin tells the old one of a folder that is
// gone, and there may be another folder of that name by now: what a program
// does in the old one must not happen in the new one. *gone says so, and the
// path gets the ending that Linux gives it. Of a deleted file Darwin may have
// forgotten the name.
static int realfs_darwin_path(int real_fd, char *buf, bool *gone) {
    struct stat self, named;
    *gone = false;
    if (fstat(real_fd, &self) < 0)
        return errno_map();
    for (int tries = 0;; tries++) {
        errno = 0;
        if (platform_fd_get_path(real_fd, buf, MAX_PATH) < 0) {
            if (errno == ENOENT && !S_ISDIR(self.st_mode) && self.st_nlink == 0) {
                *gone = true;
                strcpy(buf, "/");
                return 0;
            }
            return errno != 0 ? errno_map() : _ENAMETOOLONG; // not the raw -1 (EPERM)
        }
        if (!S_ISDIR(self.st_mode)) {
            *gone = self.st_nlink == 0;
            return 0;
        }
        if (lstat(buf, &named) == 0 ? self.st_ino == named.st_ino && self.st_dev == named.st_dev :
                errno != ENOENT && errno != ENOTDIR)
            return 0;
        // Renamed between the two looks, or gone: then the path stays.
        char again[MAX_PATH];
        if (tries == 3 || (platform_fd_get_path(real_fd, again, sizeof(again)) == 0 && strcmp(buf, again) == 0)) {
            *gone = true;
            return 0;
        }
    }
}

bool realfs_dir_gone(struct fd *fd) {
    char path[MAX_PATH];
    bool gone;
    return realfs_darwin_path(fd->real_fd, path, &gone) == 0 && gone;
}

// The path of a folder below the mount's root that Darwin has no path for:
// F_GETPATH gives at most 1024 bytes. Its name in its parent, that one's in
// the next, and so on.
static int realfs_long_path(struct fd *fd, char *buf) {
    struct stat root, dir;
    if (fstat(fd->mount->root_fd, &root) < 0 || fstat(fd->real_fd, &dir) < 0)
        return errno_map();
    if (!S_ISDIR(dir.st_mode))
        return _ENAMETOOLONG;
    size_t at = MAX_PATH - 1; // built from its end
    buf[at] = '\0';
    int cur = fd->real_fd, err = 0;
    while (dir.st_ino != root.st_ino || dir.st_dev != root.st_dev) {
        struct attrlist want = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_NAME};
        struct {
            uint32_t length;
            attrreference_t name;
            char room[NAME_MAX * 3 + 1];
        } __attribute__((aligned(4), packed)) got;
        if (fgetattrlist(cur, &want, &got, sizeof(got), 0) < 0) {
            err = errno_map();
            break;
        }
        const char *name = (char *) &got.name + got.name.attr_dataoffset;
        size_t length = strlen(name);
        if (length + 1 > at) {
            err = _ENAMETOOLONG;
            break;
        }
        at -= length;
        memcpy(buf + at, name, length);
        buf[--at] = '/';
        ino_t below = dir.st_ino;
        int parent = openat(cur, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (parent < 0) {
            err = errno_map();
            break;
        }
        if (cur != fd->real_fd)
            close(cur);
        cur = parent;
        if (fstat(cur, &dir) < 0) {
            err = errno_map();
            break;
        }
        // The host's own root: the folder is outside the mount.
        if (dir.st_ino == below) {
            err = _ENAMETOOLONG;
            break;
        }
    }
    if (cur != fd->real_fd)
        close(cur);
    if (err == 0)
        memmove(buf, buf + at, MAX_PATH - at);
    return err;
}
#endif

int realfs_getpath(struct fd *fd, char *buf) {
    errno = 0;
#ifdef __APPLE__
    bool gone;
    int err = realfs_darwin_path(fd->real_fd, buf, &gone);
    if (err == _ENOSPC || err == _ENAMETOOLONG)
        return realfs_long_path(fd, buf);
    if (err < 0)
        return err;
    if (gone)
        strlcat(buf, " (deleted)", MAX_PATH);
    if (strcmp(buf, "/ (deleted)") == 0)
        return 0; // no name is known, so none to look for in the mount
#else
    int err = platform_fd_get_path(fd->real_fd, buf, MAX_PATH);
    if (err < 0)
        return errno != 0 ? errno_map() : _ENAMETOOLONG; // not the raw -1 (EPERM)
#endif

    /* For bind-mounted dirs, F_GETPATH resolves symlinks and returns the
     * host persistent path (e.g. /Users/.../MinisChat/minis/<sid>/attachments).
     * This won't start with mount->source, so the normal prefix strip fails.
     * Detect and translate back to the Linux path. */
    char linux_path[MAX_PATH];
    if (fakefs_bind_mount_resolve_path(buf, linux_path, sizeof(linux_path))) {
        strlcpy(buf, linux_path, MAX_PATH);
        return 0;
    }

    if (strcmp(fd->mount->source, "/") != 0 || strcmp(buf, "/") == 0) {
        size_t source_len = strlen(fd->mount->source);
        /* Verify buf actually starts with mount->source before stripping.
         * F_GETPATH resolves symlinks, so bind-mounted paths may point outside
         * mount->source when the bind mount table has been cleared (e.g. after
         * app restart before mountMinis re-registers the mounts). */
        if (strncmp(buf, fd->mount->source, source_len) == 0) {
            memmove(buf, buf + source_len, MAX_PATH - source_len);
        } else if (strncmp(fd->mount->source, "/var/", 5) == 0 &&
                   strncmp(buf, "/private", 8) == 0 &&
                   strncmp(buf + 8, fd->mount->source, source_len) == 0) {
            /* F_GETPATH returns /private/var/... but mount->source is /var/...
             * Strip /private prefix + mount->source from buf. */
            memmove(buf, buf + 8 + source_len, MAX_PATH - 8 - source_len);
        } else {
            /* Outside the root and every bind mount: a folder that was
             * unmounted, or moved away by another app. Answering "/" would
             * make relative paths of a process working there act on the
             * guest root; like a deleted directory on Linux, it has no path. */
            return _ENOENT;
        }
    }
    return 0;
}

int realfs_link(struct mount *mount, const char *src, const char *dst) {
    struct realfs_at from, to;
    int res = realfs_at(mount, src, &from);
    if (res < 0)
        return res;
    res = realfs_at(mount, dst, &to);
    if (res == 0) {
        if (linkat(from.dirfd, from.leaf, to.dirfd, to.leaf, 0) < 0)
            res = errno_map();
        realfs_at_done(&to);
    }
    realfs_at_done(&from);
    return res;
}

int realfs_unlink(struct mount *mount, const char *path) {
    struct realfs_at at;
    int res = realfs_at(mount, path, &at);
    if (res < 0)
        return res;
    res = unlinkat(at.dirfd, at.leaf, 0);
    if (res < 0) {
#ifdef __APPLE__
        // Darwin uses EPERM for directory unlink; Linux callers expect EISDIR.
        int saved_errno = errno;
        struct stat statbuf;
        if (saved_errno == EPERM &&
                fstatat(at.dirfd, at.leaf, &statbuf, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISDIR(statbuf.st_mode)) {
            realfs_at_done(&at);
            return _EISDIR;
        }
        errno = saved_errno;
#endif
        res = errno_map();
    }
    realfs_at_done(&at);
    return res;
}

int realfs_rmdir(struct mount *mount, const char *path) {
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    if (unlinkat(at.dirfd, at.leaf, AT_REMOVEDIR) < 0)
        err = errno_map();
    realfs_at_done(&at);
    return err;
}

int realfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct realfs_at from, to;
    int err = realfs_at(mount, src, &from);
    if (err < 0)
        return err;
    err = realfs_at(mount, dst, &to);
    if (err == 0) {
        if (renameat(from.dirfd, from.leaf, to.dirfd, to.leaf) < 0)
            err = errno_map();
        realfs_at_done(&to);
    }
    realfs_at_done(&from);
    return err;
}

int realfs_exchange(struct mount *mount, const char *a, const char *b) {
    struct realfs_at from, to;
    int err = realfs_at(mount, a, &from);
    if (err < 0)
        return err;
    err = realfs_at(mount, b, &to);
    if (err == 0) {
#if defined(__APPLE__)
        if (renameatx_np(from.dirfd, from.leaf, to.dirfd, to.leaf, RENAME_SWAP) < 0)
            err = errno_map();
#elif defined(__linux__) && defined(SYS_renameat2)
        if (syscall(SYS_renameat2, from.dirfd, from.leaf, to.dirfd, to.leaf, 1 << 1 /* RENAME_EXCHANGE */) < 0)
            err = errno_map();
#else
        err = _EINVAL;
#endif
        realfs_at_done(&to);
    }
    realfs_at_done(&from);
    return err;
}

int realfs_symlink(struct mount *mount, const char *target, const char *link) {
    struct realfs_at at;
    int err = realfs_at(mount, link, &at);
    if (err < 0)
        return err;
    if (symlinkat(target, at.dirfd, at.leaf) < 0)
        err = errno_map();
    realfs_at_done(&at);
    return err;
}

#if defined(__APPLE__)
// A socket node made by bind(). Darwin's bind follows a symbolic link at the
// name, also one that points out of the root or the mounted folder, so it is
// given a name nobody knows, and the node is renamed to its own.
static int realfs_bind_node(int dirfd, const char *leaf, mode_t mode) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), ".termios-%08x%08x", arc4random(), arc4random());
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;
    int err = lock_fchdir(dirfd);
    if (err == 0) {
        err = bind(sock, (struct sockaddr *) &addr, sizeof(addr));
        int saved = errno;
        unlock_fchdir();
        errno = saved;
    }
    if (err == 0) {
        err = fchmodat(dirfd, addr.sun_path, mode, AT_SYMLINK_NOFOLLOW);
        if (err == 0)
            err = renameatx_np(dirfd, addr.sun_path, dirfd, leaf, RENAME_EXCL);
        if (err < 0) {
            int saved = errno;
            unlinkat(dirfd, addr.sun_path, 0);
            errno = saved;
        }
    }
    int saved = errno;
    close(sock);
    errno = saved;
    return err;
}
#endif

int realfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ UNUSED(dev)) {
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    if (!S_ISFIFO(mode) && !S_ISREG(mode) && !S_ISSOCK(mode)) {
        // Linux answers EEXIST for a name that exists before anything else.
        struct stat existing;
        err = fstatat(at.dirfd, at.leaf, &existing, AT_SYMLINK_NOFOLLOW) == 0 ? _EEXIST : _EPERM;
        realfs_at_done(&at);
        return err;
    }
    if (S_ISFIFO(mode)) {
        // Only this thread's working directory moves (util/fchdir.h).
        err = lock_fchdir(at.dirfd);
        if (err == 0) {
            err = mkfifo(at.leaf, mode & ~S_IFMT);
            int saved = errno;
            unlock_fchdir();
            errno = saved;
        }
    } else if (S_ISREG(mode)) {
        err = openat(at.dirfd, at.leaf, O_CREAT|O_EXCL|O_RDONLY|O_NOFOLLOW, mode & ~S_IFMT);
        if (err >= 0)
            err = close(err);
    } else {
        // The node only names a guest AF_UNIX socket (its identity is the
        // inode; see unix_socket_get), so make a real one. Linux lets anyone
        // mknod a socket; where that is refused, binding a throwaway socket
        // to the name leaves the same node behind.
#if defined(__APPLE__)
        // Host mknodat() exists only from iOS 16 and macOS 13, and Darwin
        // refuses socket nodes to non-root anyway: always bind.
        err = realfs_bind_node(at.dirfd, at.leaf, mode & 0777);
#else
        err = mknodat(at.dirfd, at.leaf, S_IFSOCK | (mode & 0777), 0);
        if (err < 0 && errno == EPERM) {
            struct sockaddr_un addr = {.sun_family = AF_UNIX};
            const char *name = at.leaf;
            int sock = socket(AF_UNIX, SOCK_STREAM, 0);
            if (sock < 0) {
                err = errno_map();
                realfs_at_done(&at);
                return err;
            }
            if (lock_fchdir(at.dirfd) < 0) {
                err = errno_map();
                close(sock);
                realfs_at_done(&at);
                return err;
            }
            if (strlen(name) < sizeof(addr.sun_path)) {
                strcpy(addr.sun_path, name);
                err = bind(sock, (struct sockaddr *) &addr, sizeof(addr));
                // The name itself: a link renamed into place since the
                // bind is not followed.
                if (err == 0)
                    err = fchmodat(at.dirfd, at.leaf, mode & 0777, AT_SYMLINK_NOFOLLOW);
            } else {
                err = -1;
                errno = ENAMETOOLONG;
            }
            int saved = errno;
            unlock_fchdir();
            close(sock);
            // bind() names an existing name EADDRINUSE; mknod says EEXIST.
            errno = saved == EADDRINUSE ? EEXIST : saved;
        }
#endif
    }
    if (err < 0)
        err = errno_map();
    realfs_at_done(&at);
    return err;
}

int realfs_truncate(struct mount *mount, const char *path, off_t_ size) {
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    int fd = openat(at.dirfd, at.leaf, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        err = errno_map();
    realfs_at_done(&at);
    if (fd < 0)
        return err;
    if (ftruncate(fd, size) < 0)
        err = errno_map();
    close(fd);
    return err;
}

// Held while a mode is changed, so that clearing the set-user-ID bits (reads
// the mode and writes it back) and a chmod do not undo each other.
static lock_t mode_lock = LOCK_INITIALIZER;

int realfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (attr.type == attr_size)
        return realfs_truncate(mount, path, attr.size);
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    int root = at.dirfd;
    path = at.leaf;
    // The guest walk has resolved every link the guest should follow: a link
    // at the leaf here is the object itself, never followed on the host.
    lock(&mode_lock);
    if (attr.type == attr_kill_priv) {
        struct stat info;
        if (fstatat(root, path, &info, AT_SYMLINK_NOFOLLOW) < 0)
            err = errno_map();
        attr = make_attr(mode, setattr_chown_mode(info.st_mode) & 07777);
        if (err < 0 || attr.mode == (info.st_mode & 07777)) {
            unlock(&mode_lock);
            realfs_at_done(&at);
            return err;
        }
    }
    switch (attr.type) {
        case attr_uid:
            err = fchownat(root, path, attr.uid, -1, AT_SYMLINK_NOFOLLOW);
            if (err < 0 && errno == EPERM)
                err = 0; // silently ignore, we're not root on host
            break;
        case attr_gid:
            err = fchownat(root, path, attr.gid, -1, AT_SYMLINK_NOFOLLOW);
            if (err < 0 && errno == EPERM)
                err = 0;
            break;
        case attr_mode:
            err = fchmodat(root, path, attr.mode, AT_SYMLINK_NOFOLLOW);
#if defined(__linux__)
            // An older C library or kernel cannot do this without following
            // and refuses it for every file; a link stays refused.
            if (err < 0 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
                struct stat info;
                if (fstatat(root, path, &info, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISLNK(info.st_mode))
                    err = fchmodat(root, path, attr.mode, 0);
                else
                    errno = EOPNOTSUPP;
            }
#endif
            break;
        default:
            TODO("other attrs");
    }
    if (err < 0)
        err = errno_map();
    unlock(&mode_lock);
    realfs_at_done(&at);
    return err;
}

// Truncates the file of a host descriptor that is open for reading only, by
// another one: the file is the same, or it is not touched.
static int truncate_again(struct fd *fd, off_t_ size) {
    char path[MAX_PATH];
    struct stat had, found;
    int err = realfs_getpath(fd, path);
    if (err < 0)
        return err;
    int again = realfs_host_openat(fd->mount, path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW, 0);
    if (again < 0)
        return again;
    if (fstat(fd->real_fd, &had) < 0 || fstat(again, &found) < 0)
        err = errno_map();
    else if (had.st_dev != found.st_dev || had.st_ino != found.st_ino)
        err = _ENOENT;
    else if (ftruncate(again, size) < 0)
        err = errno_map();
    close(again);
    return err;
}

int realfs_fsetattr(struct fd *fd, struct attr attr) {
    int real_fd = fd->real_fd;
    int err;
    switch (attr.type) {
        case attr_uid:
            err = fchown(real_fd, attr.uid, -1);
            if (err < 0 && errno == EPERM)
                return 0;
            break;
        case attr_gid:
            err = fchown(real_fd, attr.gid, -1);
            if (err < 0 && errno == EPERM)
                return 0;
            break;
        case attr_mode:
        case attr_kill_priv: {
            // Locked as in realfs_setattr.
            struct stat info;
            lock(&mode_lock);
            err = attr.type == attr_mode ? 0 : fstat(real_fd, &info);
            if (err == 0)
                err = fchmod(real_fd, attr.type == attr_mode ? attr.mode : setattr_chown_mode(info.st_mode) & 07777);
            if (err < 0)
                err = errno_map();
            unlock(&mode_lock);
            return err;
        }
        case attr_size:
            err = ftruncate(real_fd, attr.size);
            // O_TRUNC with O_RDONLY.
            if (err < 0 && errno == EINVAL && (fcntl(real_fd, F_GETFL) & O_ACCMODE) == O_RDONLY)
                return truncate_again(fd, attr.size);
            break;
        default: abort();
    }
    if (err < 0)
        return errno_map();
    return err;
}

// "Now" and "leave it" are other numbers on Darwin.
static struct timespec host_utime(struct timespec t) {
    if (t.tv_nsec == (1l << 30) - 1)
        t.tv_nsec = UTIME_NOW;
    else if (t.tv_nsec == (1l << 30) - 2)
        t.tv_nsec = UTIME_OMIT;
    return t;
}

int realfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct timespec times[2] = {host_utime(atime), host_utime(mtime)};
    return futimens(fd->real_fd, times) < 0 ? errno_map() : 0;
}

int realfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct timespec times[2] = {host_utime(atime), host_utime(mtime)};
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    if (utimensat(at.dirfd, at.leaf, times, AT_SYMLINK_NOFOLLOW) < 0)
        err = errno_map();
    realfs_at_done(&at);
    return err;
}

int realfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct realfs_at at;
    int err = realfs_at(mount, path, &at);
    if (err < 0)
        return err;
    if (mkdirat(at.dirfd, at.leaf, mode) < 0)
        err = errno_map();
    realfs_at_done(&at);
    return err;
}

static int realfs_flock_wait(int fd, int operation) {
    int res;
    do {
        HOST_WAIT(res, realfs_should_surface_eintr(), flock(fd, operation));
    } while (res < 0 && errno == EINTR && !realfs_should_surface_eintr());
    return res;
}

int realfs_flock(struct fd *fd, int operation) {
    // One of the three, as Linux checks it: Darwin has another error for none.
    int kind = operation & ~LOCK_NB_;
    if (kind != LOCK_SH_ && kind != LOCK_EX_ && kind != LOCK_UN_)
        return _EINVAL;
    int real_op = 0;
    if (operation & LOCK_SH_) real_op |= LOCK_SH;
    if (operation & LOCK_EX_) real_op |= LOCK_EX;
    if (operation & LOCK_UN_) real_op |= LOCK_UN;
    if (operation & LOCK_NB_) real_op |= LOCK_NB;
    int res = real_op & (LOCK_NB | LOCK_UN) ? flock(fd->real_fd, real_op) : realfs_flock_wait(fd->real_fd, real_op);
    if (res < 0)
        return errno_map(); // a raw -1 reads as EPERM in the guest
    return 0;
}

int realfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct statvfs vfs = {};
    fstatvfs(mount->root_fd, &vfs);
    stat->bsize = vfs.f_bsize;
    stat->blocks = vfs.f_blocks;
    stat->bfree = vfs.f_bfree;
    stat->bavail = vfs.f_bavail;
    stat->files = vfs.f_files;
    stat->ffree = vfs.f_ffree;
    stat->namelen = vfs.f_namemax;
    stat->frsize = vfs.f_frsize;
    return 0;
}

int (*realfs_guest_mount_policy)(const char *host_path);
__thread bool realfs_mounting_for_guest;

// Asks the policy about the directory actually opened, so a symlink swapped
// in after realpath() cannot redirect the mount.
static int realfs_check_guest_mount(int root_fd) {
    char path[MAX_PATH];
    if (platform_fd_get_path(root_fd, path, sizeof(path)) < 0)
        return _EPERM;
    return realfs_guest_mount_policy(path);
}

int realfs_mount(struct mount *mount) {
    char *source_realpath = realpath(mount->source, NULL);
    if (source_realpath == NULL)
        return errno_map();
    free((void *) mount->source);
    mount->source = source_realpath;

    mount->root_fd = open(mount->source, O_DIRECTORY);
    if (mount->root_fd < 0)
        return errno_map();
    if (realfs_mounting_for_guest && realfs_guest_mount_policy != NULL) {
        int err = realfs_check_guest_mount(mount->root_fd);
        if (err < 0) {
            close(mount->root_fd);
            return err;
        }
    }
    return 0;
}

int realfs_fsync(struct fd *fd) {
    int err = fsync(fd->real_fd);
    if (err < 0)
        return errno_map();
    return 0;
}

int realfs_getflags(struct fd *fd) {
    int flags = fcntl(fd->real_fd, F_GETFL);
    if (flags < 0)
        return errno_map();
    return open_flags_fake_from_real(flags);
}

int realfs_setflags(struct fd *fd, dword_t flags) {
    int ret = fcntl(fd->real_fd, F_SETFL, open_flags_real_from_fake(flags));
    if (ret < 0)
        return errno_map();
    fd->flags = (fd->flags & ~(O_APPEND_ | O_NONBLOCK_)) | (flags & (O_APPEND_ | O_NONBLOCK_));
    return 0;
}

#ifdef __APPLE__
// Zeros written over from..to, for the ends of a range that whole blocks do
// not cover.
static int host_write_zeros(int fd, off_t from, off_t to) {
    static const char zeros[4096];
    while (from < to) {
        size_t n = to - from < (off_t) sizeof(zeros) ? (size_t) (to - from) : sizeof(zeros);
        ssize_t done = pwrite(fd, zeros, n, from);
        if (done < 0 && errno == EINTR)
            continue;
        if (done < 0)
            return errno_map();
        from += done;
    }
    return 0;
}
#endif

int realfs_fallocate(struct fd *fd, int mode, off_t_ offset, off_t_ len) {
#if defined(__linux__)
    // The numbers are the host's own. The size is the caller's to change.
    long res;
    do {
        res = syscall(SYS_fallocate, fd->real_fd, mode | FALLOC_FL_KEEP_SIZE_, (off_t) offset, (off_t) len);
    } while (res < 0 && errno == EINTR && !realfs_should_surface_eintr());
    return res < 0 ? errno_map() : 0;
#elif defined(__APPLE__)
    struct stat stat;
    if (fstat(fd->real_fd, &stat) < 0)
        return errno_map();
    off_t end = offset + len;
    if (mode & (FALLOC_FL_PUNCH_HOLE_ | FALLOC_FL_ZERO_RANGE_)) {
        if (end > stat.st_size)
            end = stat.st_size;
        const off_t block = stat.st_blksize > 0 ? stat.st_blksize : 4096;
        off_t first = (offset + block - 1) / block * block, last = end / block * block;
        if (offset >= end)
            return 0;
        // An append-only descriptor may put the zeros elsewhere.
        if (first >= last || (fd->flags & O_APPEND_))
            return _EOPNOTSUPP;
        fpunchhole_t hole = {.fp_offset = first, .fp_length = last - first};
        if (fcntl(fd->real_fd, F_PUNCHHOLE, &hole) < 0)
            return _EOPNOTSUPP;
        int err = host_write_zeros(fd->real_fd, offset, first);
        return err < 0 ? err : host_write_zeros(fd->real_fd, last, end);
    }
    // Room can only be had after what the file has already.
    off_t have = (off_t) stat.st_blocks * 512;
    if (end <= have || end <= stat.st_size)
        return 0;
    fstore_t store = {.fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE, .fst_length = end - have};
    if (fcntl(fd->real_fd, F_PREALLOCATE, &store) < 0)
        return errno == ENOSPC || errno == EDQUOT ? errno_map() : _EOPNOTSUPP;
    return 0;
#else
    return _EOPNOTSUPP;
#endif
}

ssize_t realfs_ioctl_size(int cmd) {
    if (cmd == FIONREAD_)
        return sizeof(dword_t);
    if (cmd == TCGETS_)
        return sizeof(struct termios_);
    if (cmd == TIOCGWINSZ_)
        return sizeof(struct winsize_);
    return -1;
}

int realfs_ioctl(struct fd *fd, int cmd, void *arg) {
    int err;
    size_t nread;
    switch (cmd) {
        case FIONREAD_:
            err = ioctl(fd->real_fd, FIONREAD, &nread);
            if (err < 0)
                return errno_map();
            *(dword_t *) arg = nread;
            return 0;
        case TCGETS_:
            // For piped stdio fds backed by a real host TTY, return a
            // plausible termios so that musl isatty() succeeds.
            if (isatty(fd->real_fd)) {
                struct termios host_termios;
                if (tcgetattr(fd->real_fd, &host_termios) == 0) {
                    struct termios_ *guest = (struct termios_ *)arg;
                    memset(guest, 0, sizeof(*guest));
                    guest->iflags = host_termios.c_iflag;
                    guest->oflags = host_termios.c_oflag;
                    guest->cflags = host_termios.c_cflag;
                    guest->lflags = host_termios.c_lflag;
                    return 0;
                }
            }
            return _ENOTTY;
        case TIOCGWINSZ_: {
            // libuv calls TIOCGWINSZ during uv_tty_init to get terminal size.
            if (isatty(fd->real_fd)) {
                struct winsize host_ws;
                if (ioctl(fd->real_fd, TIOCGWINSZ, &host_ws) == 0) {
                    struct winsize_ *guest_ws = (struct winsize_ *)arg;
                    guest_ws->row = host_ws.ws_row;
                    guest_ws->col = host_ws.ws_col;
                    guest_ws->xpixel = host_ws.ws_xpixel;
                    guest_ws->ypixel = host_ws.ws_ypixel;
                    return 0;
                }
            }
            return _ENOTTY;
        }
    }
    return _ENOTTY;
}

const struct fs_ops realfs = {
    .name = "real", .magic = 0x7265616c,
    .mount = realfs_mount,
    .statfs = realfs_statfs,

    .open = realfs_open,
    .readlink = realfs_readlink,
    .link = realfs_link,
    .unlink = realfs_unlink,
    .rmdir = realfs_rmdir,
    .rename = realfs_rename,
    .symlink = realfs_symlink,
    .mknod = realfs_mknod,

    .close = realfs_close,
    .stat = realfs_stat,
    .fstat = realfs_fstat,
    .setattr = realfs_setattr,
    .fsetattr = realfs_fsetattr,
    .utime = realfs_utime,
    .futime = realfs_futime,
    .getpath = realfs_getpath,
    .flock = realfs_flock,

    // No extended attributes (ENOTSUP). The files are the user's, and on
    // Darwin theirs are Finder's and iCloud's: cp -a or tar would copy them
    // into places they do not belong, or drop them. A guest has no names of
    // its own to keep beside them there, as Darwin has no user.* and knows
    // nothing of who may see trusted.*.
    .mkdir = realfs_mkdir,
};

const struct fd_ops realfs_fdops = {
    .read = realfs_read,
    .write = realfs_write,
    .pread = realfs_pread,
    .pwrite = realfs_pwrite,
    .readdir = realfs_readdir,
    .telldir = realfs_telldir,
    .seekdir = realfs_seekdir,
    .lseek = realfs_lseek,
    .mmap = realfs_mmap,
    .poll = realfs_poll,
    .ioctl_size = realfs_ioctl_size,
    .ioctl = realfs_ioctl,
    .fsync = realfs_fsync,
    .fallocate = realfs_fallocate,
    .close = realfs_close,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
};
