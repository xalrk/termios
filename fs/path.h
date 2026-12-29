#ifndef PATH_H
#define PATH_H

#define AT_PWD (struct fd *) -2

#define N_SYMLINK_FOLLOW 1
#define N_SYMLINK_NOFOLLOW 2
// Write and search permission on the directory holding the last component,
// as Linux asks for a call that creates it (checked when it does not exist
// yet), that removes it (checked when it exists), or both, for the target
// of a rename (checked always).
#define N_PARENT_DIR_WRITE 4
#define N_PARENT_DIR_REMOVE 8
// openat2(2)'s limits on the walk: no symbolic link at all, no link of /proc
// that stands for an open file (ELOOP), nothing outside the directory the
// walk starts from (EXDEV), no other mount (EXDEV).
#define N_NO_SYMLINKS 16
#define N_NO_MAGICLINKS 32
#define N_BENEATH 64
#define N_NO_XDEV 128

// Normalizes the path specified and writes the result into the out buffer.
//
// Normalization means:
//  - prepending the current or root directory
//  - converting multiple slashes into one
//  - resolving . and ..
//  - resolving symlinks, skipping the last path component if the follow_links
//    argument is true
// The result will always begin with a slash or be empty.
//
// If the normalized path plus the null terminator would be longer than
// MAX_PATH, _ENAMETOOLONG is returned. The out buffer is expected to be at
// least MAX_PATH in size.
//
// at is the file descriptor to use as a base to interpret relative paths. If
// at is AT_PWD, uses current->pwd (with appropriate locking).
int path_normalize(struct fd *at, const char *path, char *out, int flags);
// Explicit retained filesystem snapshot, including root-aware symlinks/.. .
struct fs_info;
int path_normalize_in_fs(struct fs_info *fs, struct fd *at,
        const char *path, char *out, int flags);
// path_normalize for openat2: with in_root the directory at is the root of
// the walk (RESOLVE_IN_ROOT), for absolute paths and links too.
int path_normalize_how(struct fd *at, const char *path, char *out, int flags, bool in_root);
bool path_is_normalized(const char *path);

// The type, permissions, owner, and inode of what is at a path of a mount, or
// of an open file: what the checks of a call ask for. A fakefs has them in
// its database. The host, which its stat asks for the size and the times, is
// left out, so that an entry whose host file is gone still answers. The rest
// of stat is not set then. 0 or an error.
struct mount;
struct statbuf;
int path_stat_entry(struct mount *mount, const char *path, struct statbuf *stat);
int fd_stat_entry(struct fd *fd, struct statbuf *stat);

// Set when the last walk of this thread ended, with ENOENT, at a /proc/PID/fd/N
// whose file has no path (a pipe, a memory file): the process and the
// descriptor. The process is 0 after any other walk.
extern __thread int path_link_pid, path_link_fd;

// Helper function for iterating through a normalized path.
//
// The *path pointer is advanced to point to the next /, and the next path
// component is copied to component. component must point to a buffer large
// enough to hold a string of MAX_NAME characters.
//
// If the next path component was successfully copied, returns true; otherwise
// returns false. If an error occurred, *err is set to the error code.
// Otherwise, the end of the path has been reached.
bool path_next_component(const char **path, char *component, int *err);

#endif
