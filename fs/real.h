#ifndef FS_REAL_H
#define FS_REAL_H

#include "kernel/fs.h"

extern const struct fd_ops realfs_fdops;
extern const struct fs_ops realfs;

// Decides whether a guest program may mount a host directory with
// "mount -t real". host_path is the directory that was opened, with symbolic
// links and ".." resolved by the host. Returns 0 to allow or a negative errno.
// NULL, the default, allows every directory; the app sets a policy at startup.
// Mounts the app makes itself, including the root filesystem and folders
// picked in the Files picker, are never checked.
// Lock order: the policy runs with mounts_lock held, and exit paths take
// pids_lock before mounts_lock, so it must not take pids_lock or call
// anything that does (process names, signals, the permission broker's prompts).
extern int (*realfs_guest_mount_policy)(const char *host_path);
// True on the thread that runs mount(2) for a realfs mount, while it runs.
extern __thread bool realfs_mounting_for_guest;

struct fd *realfs_open(struct mount *mount, const char *path, int flags, int mode);
// Clears O_NONBLOCK on a host descriptor opened with it only so that the
// open of a FIFO would not wait for the other end.
void realfs_clear_nonblock(int real_fd);

// open() and lstat() of a path on a realfs or fakefs mount, walking it one
// directory at a time without following host links (see realfs_at). Return a
// host descriptor or 0, or a negative errno.
struct stat;
int realfs_host_openat(struct mount *mount, const char *path, int real_flags, int mode);
int realfs_host_lstat(struct mount *mount, const char *path, struct stat *st);
// Fills in when the file was made, if that is wanted and known: fd is the file,
// or -1 after realfs_host_lstat in the same thread.
void realfs_birth_time(struct statbuf *to, const struct stat *host, int fd);
// The host path of a guest path on a realfs or fakefs mount, for a host
// program or service that takes paths: found with the same walk, and only
// when the host's own name for what it opened is that path, so the path
// crosses no host link and lies inside the mount's host directory (on a
// fakefs, its data directory or the folder of the bind mount the path is
// under). Returns 0, or a negative errno (ELOOP for a link at the end,
// EXDEV when the names differ).
int realfs_contained_host_path(struct mount *mount, const char *path, char *out, size_t size);

ssize_t realfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize);
int realfs_link(struct mount *mount, const char *src, const char *dst);
int realfs_unlink(struct mount *mount, const char *path);
int realfs_rmdir(struct mount *mount, const char *path);
int realfs_rename(struct mount *mount, const char *src, const char *dst);
// The two names trade files, at once; EINVAL where the host cannot.
int realfs_exchange(struct mount *mount, const char *a, const char *b);
int realfs_symlink(struct mount *mount, const char *target, const char *link);
int realfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ UNUSED(dev));

int realfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat);
int realfs_statfs(struct mount *mount, struct statfsbuf *stat);
int realfs_fstat(struct fd *fd, struct statbuf *fake_stat);
int realfs_setattr(struct mount *mount, const char *path, struct attr attr);
int realfs_fsetattr(struct fd *fd, struct attr attr);

int realfs_mkdir(struct mount *mount, const char *path, mode_t_ mode);

int realfs_truncate(struct mount *mount, const char *path, off_t_ size);
int realfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime);
int realfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime);

int realfs_statfs(struct mount *mount, struct statfsbuf *stat);
int realfs_flock(struct fd *fd, int operation);
int realfs_getpath(struct fd *fd, char *buf);
// After a host call ended with EINTR: whether the guest is to see it (a
// signal is there for the calling thread, or its process is exiting), or
// the call is to be made again.
bool realfs_should_surface_eintr(void);
ssize_t realfs_read(struct fd *fd, void *buf, size_t bufsize);
ssize_t realfs_write(struct fd *fd, const void *buf, size_t bufsize);
ssize_t realfs_pwrite(struct fd *fd, const void *buf, size_t bufsize, off_t off);
#ifdef __APPLE__
// Darwin counts links of a folder that has been removed.
bool realfs_dir_gone(struct fd *fd);
// Linux's pwrite on a file open for appending writes at its end, whatever the
// offset, and Darwin's at the offset. realfs_append does what Linux does; the
// caller holds fd->lock, as the position moves and is put back.
bool realfs_appends(struct fd *fd);
ssize_t realfs_append(struct fd *fd, const void *buf, size_t bufsize);
#endif

int realfs_readdir(struct fd *fd, struct dir_entry *entry);
unsigned long realfs_telldir(struct fd *fd);
void realfs_seekdir(struct fd *fd, unsigned long ptr);

off_t realfs_lseek(struct fd *fd, off_t offset, int whence);

int realfs_poll(struct fd *fd);
int realfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);
int realfs_fsync(struct fd *fd);
int realfs_fallocate(struct fd *fd, int mode, off_t_ offset, off_t_ len);
int realfs_getflags(struct fd *fd);
int realfs_setflags(struct fd *fd, dword_t arg);
ssize_t realfs_ioctl_size(int cmd);
int realfs_ioctl(struct fd *fd, int cmd, void *arg);
int realfs_close(struct fd *fd);

#endif
