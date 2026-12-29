#ifndef ISH_INTERNAL
#error "for internal use only"
#endif

#ifndef FS_FAKE_H
#define FS_FAKE_H

#include <stdbool.h>
#include <stddef.h>
#include "kernel/fs.h"
#include "fs/fake-db.h"
#include "misc.h"

// One step of a path walk: what is at path. A link's text goes to link (not
// terminated, at most size bytes) and its length is returned; for anything
// else the answer is _EINVAL, as it is with link NULL, and _ENOENT when there
// is nothing. stat gets the mode, owner, and inode of what is no link: only
// what the database tells, without asking the host.
int fakefs_step(struct mount *mount, const char *path, char *link, size_t size, struct statbuf *stat);
// The same part of an open file's stat.
int fakefs_fstat_entry(struct fd *fd, struct statbuf *stat);

struct fd *fakefs_open_inode(struct mount *mount, ino_t inode);

/* Bind mount API — redirect a fakefs path to an external host directory.
 * Creates a symlink in data/ and auto-creates meta.db entries on access.
 * Can be called from Swift/ObjC after the kernel has booted.
 *
 * `read_only`: when true, the top-level mount directory's meta.db entry is
 * written with mode 0555 (dr-xr-xr-x) instead of 0755, so iSH's generic
 * N_PARENT_DIR_WRITE check rejects any create/unlink/rename/rmdir with
 * EACCES at the normal access-check layer — no special fakefs plumbing
 * required. Existing writable mounts should pass `false`. */
int fakefs_bind_mount(const char *linux_path, const char *host_path, bool read_only);
int fakefs_bind_unmount(const char *linux_path);

/* Names the user mounted folders are for, the one the app logs in as. This
 * holds for folders mounted below /mnt, below /media, and below home, which
 * counts only when it is an absolute path below /home (NULL for none). Files
 * there without guest metadata show this owner and group instead of root's,
 * and the mount points, those mounted now included, are given to the user
 * once, while they are as mounting made them; a later chown stays. A folder
 * mounted anywhere else is root's, and so are its files. Modes do not change.
 * May be called at any time after boot; uid 0 means nobody. */
int fakefs_bind_set_owner(uid_t_ uid, uid_t_ gid, const char *home);

/* Translate a resolved host path back to a Linux path via bind mount table.
 * Returns true and writes to out_path if a match was found. */
bool fakefs_bind_mount_resolve_path(const char *resolved, char *out_path, size_t out_size);

/* Whether a resolved host path lies in a folder mounted read-only, whichever
 * mount point it was reached by, and whether a guest path does. A host folder
 * can be mounted twice, or within another, with only one of them read-only:
 * the host path alone cannot tell, and counts as read-only then. */
bool fakefs_host_path_read_only(const char *resolved);
bool fakefs_path_read_only(const char *path);

/* Translate a Linux (guest) path to its resolved host path via bind mount
 * table. Returns true and writes to out_path on a match. Used by native
 * offload handlers that execute on the host but receive guest paths. */
bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size);

/* For a guest path at or under a bind mount: opens the mount's host folder
 * (*root_fd, or a negative errno) and writes the rest of the path, relative
 * to it, to rest ("" for the mount point). Returns false for other paths. The
 * caller walks rest one component at a time without following host links. */
bool fakefs_bind_root(const char *path, int *root_fd, char *rest, size_t rest_size);

#endif
