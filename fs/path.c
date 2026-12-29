#include <string.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include "kernel/calls.h"
#include "fs/path.h"
#include "fs/real.h"
#include "misc.h"
#define ISH_INTERNAL
#include "fs/fake.h"

int path_stat_entry(struct mount *mount, const char *path, struct statbuf *stat) {
    if (mount->fs != &fakefs)
        return mount->fs->stat != NULL ? mount->fs->stat(mount, path, stat) : _ENOSYS;
    int res = fakefs_step(mount, path, NULL, 0, stat);
    return res == _EINVAL ? 0 : res;
}

int fd_stat_entry(struct fd *fd, struct statbuf *stat) {
    return fd->mount->fs == &fakefs ? fakefs_fstat_entry(fd, stat) : fd->mount->fs->fstat(fd, stat);
}

// Creating or removing an entry needs write and search permission on its
// directory. As on Linux the entry is looked up first: creating one that
// exists and removing one that does not are left to the file system call,
// which answers EEXIST or ENOENT (or opens the existing file). In a sticky
// directory (S_ISVTX, such as /tmp) only the owner of the entry or of the
// directory may remove it or rename it, or replace it by a rename.
// On a read-only mount nobody creates or removes anything: EROFS, which Linux
// finds before it looks at write permission on the directory, for root too.
static int check_parent_write(const char *path, int flags) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return 0; // the root itself
    char parent[MAX_PATH];
    size_t len = slash - path;
    memcpy(parent, path, len);
    parent[len] = '\0';
    struct mount *at, *mount = mount_lookup(parent, &at);
    bool writable = mount_writable(at);
    mount_release(at);
    if (writable && fs_superuser()) {
        mount_release(mount);
        return 0;
    }
    int want = flags & (N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE);
    char buf[MAX_PATH];
    struct statbuf stat, entry;
    strcpy(buf, path);
    struct mount *entry_mount = find_mount_and_trim_path(buf);
    // One to be removed is checked for whatever its file system has of it. One
    // to be made is not checked for when it is there: that must be sure.
    bool exists = (want & N_PARENT_DIR_REMOVE ? path_stat_entry(entry_mount, buf, &entry) :
            entry_mount->fs->stat(entry_mount, buf, &entry)) >= 0;
    mount_release(entry_mount);
    if (want != (N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE) && exists != (want == N_PARENT_DIR_REMOVE)) {
        mount_release(mount);
        return 0;
    }
    int err = path_stat_entry(mount, parent, &stat);
    mount_release(mount);
    if (err < 0)
        return err;
    err = access_check(&stat, AC_X);
    if (err < 0)
        return err;
    if (!writable)
        return _EROFS;
    err = access_check(&stat, AC_W);
    if (err < 0)
        return err;
    if ((want & N_PARENT_DIR_REMOVE) && exists && (stat.mode & S_ISVTX) &&
            current->fsuid != entry.uid && current->fsuid != stat.uid)
        return _EPERM;
    return 0;
}

// Linux's protected symlinks (fs.protected_symlinks = 1), for root too: a
// link in a sticky directory that everyone may write to (/tmp) is followed
// only by its owner, or when the directory's owner owns the link. Stops a
// link planted in /tmp from sending a root program's open elsewhere.
// link_path is the link's path inside mount.
static int may_follow_link(struct mount *mount, const char *link_path) {
    if (current == NULL || mount->fs->stat == NULL)
        return 0;
    const char *slash = strrchr(link_path, '/');
    if (slash == NULL)
        return 0;
    char dir_path[MAX_PATH];
    size_t len = slash - link_path;
    memcpy(dir_path, link_path, len);
    dir_path[len] = '\0';
    struct statbuf dir, link;
    if (path_stat_entry(mount, dir_path, &dir) < 0)
        return 0;
    if ((dir.mode & (S_ISVTX | S_IWOTH)) != (S_ISVTX | S_IWOTH))
        return 0;
    if (path_stat_entry(mount, link_path, &link) < 0)
        return 0;
    if (link.uid == current->fsuid || link.uid == dir.uid)
        return 0;
    return _EACCES;
}

// Linux's limits on one name and on the links followed in one walk.
#define COMPONENT_MAX 255
#define MAX_SYMLINKS 40

// A link of /proc that names an open file rather than a path.
static bool is_magic_link(struct mount *mount, const char *path) {
    if (mount->fs != &procfs)
        return false;
    const char *name = strrchr(path, '/');
    if (name == NULL)
        return false;
    name++;
    return strstr(path, "/fd/") != NULL || strcmp(name, "exe") == 0 || strcmp(name, "cwd") == 0 ||
        strcmp(name, "root") == 0;
}

// Whether two normalized paths are on the same mount.
static bool same_mount(const char *a, const char *b) {
    char buf[MAX_PATH];
    strcpy(buf, a);
    struct mount *first = mount_find(buf);
    strcpy(buf, b);
    struct mount *second = mount_find(buf);
    bool same = first == second;
    mount_release(first);
    mount_release(second);
    return same;
}

__thread int path_link_pid, path_link_fd;

// Whether a link of /proc, the last of a path, names a file that cannot be
// found by the link's text; then says which in path_link_pid.
static bool ends_at_open_file(struct mount *mount, const char *path, const char *target) {
    if (mount->fs != &procfs || (target[0] == '/' && strncmp(target, "/memfd:", 7) != 0))
        return false;
    int pid, tid, n, end = 0;
    if (sscanf(path, "/%d/task/%d/fd/%d%n", &pid, &tid, &n, &end) == 3)
        pid = tid;
    else if (sscanf(path, "/%d/fd/%d%n", &pid, &n, &end) != 2)
        return false;
    if (path[end] != '\0')
        return false;
    path_link_pid = pid;
    path_link_fd = n;
    return true;
}

// Whether a walk may look up a name in the directory dir, which no component
// of the walk has led to. Root may enter any.
static int may_search(const char *dir) {
    if (fs_superuser() || *dir == '\0' || strcmp(dir, "/") == 0)
        return 0;
    char path[MAX_PATH];
    strcpy(path, dir);
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat;
    int err = path_stat_entry(mount, path, &stat);
    mount_release(mount);
    return err >= 0 && S_ISDIR(stat.mode) ? access_check(&stat, AC_X) : 0;
}

// The error for a walk that goes on from path, a directory that could not be
// looked up, to "." or "..". In a fakefs a directory may be there without an
// entry: one whose archive did not name it, or a mount point being made.
static int walk_from_missing(const char *path, int err) {
    char buf[MAX_PATH];
    strcpy(buf, path);
    struct mount *mount = find_mount_and_trim_path(buf);
    struct stat host;
    if (mount->fs == &fakefs && realfs_host_lstat(mount, buf, &host) == 0)
        err = 0;
    mount_release(mount);
    return err;
}

static int __path_normalize(const char *at_path, const char *path, char *out,
        int flags, const char *root_path) {
    char expanded[MAX_PATH];
    int levels = 0;
    path_link_pid = 0;
    const char *start = at_path != NULL ? at_path : "";
restart:;
    // you must choose one
    if (flags & N_SYMLINK_FOLLOW)
        assert(!(flags & N_SYMLINK_NOFOLLOW));
    else
        assert(flags & N_SYMLINK_NOFOLLOW);

    const char *p = path;
    char *o = out;
    *o = '\0';
    int n = MAX_PATH - 1;

    if (strcmp(path, "") == 0)
        return _ENOENT;

    if (at_path != NULL && strcmp(at_path, "/") != 0) {
        size_t at_len = strlen(at_path);
        if (at_len >= MAX_PATH)
            return _ENAMETOOLONG;
        memcpy(o, at_path, at_len + 1);
        n -= at_len;
        o += at_len;
    }

    while (*p == '/')
        p++;

    // A search goes through the directory it starts in too, also for "." and
    // "..", and through those that ".." leads up to from there. The part of
    // out before searched has been asked about, or was walked through.
    size_t searched = o - out;
    // Where out ends with the first directory that is missing, and the error.
    // What is looked up below it is missing too; only "." and ".." have to be
    // refused.
    size_t missing = 0;
    int missing_err = 0;
    if (at_path != NULL && *p != '\0') {
        int err = may_search(out);
        if (err < 0)
            return err;
    }

    while (*p != '\0') {
        if (p[0] == '.') {
            if (p[1] == '\0' || p[1] == '/') {
                // single dot path component, ignore
                p++;
                while (*p == '/')
                    p++;
                continue;
            } else if (p[1] == '.' && (p[2] == '\0' || p[2] == '/')) {
                // double dot path component, delete the last component
                size_t floor = root_path ? strlen(root_path) : 0;
                if ((flags & N_BENEATH) && (size_t) (o - out) <= floor)
                    return _EXDEV;
                if (missing != 0 && (size_t) (o - out) <= missing) {
                    *o = '\0';
                    int err = walk_from_missing(out, missing_err);
                    if (err < 0)
                        return err;
                    missing = 0;
                }
                if ((size_t)(o - out) > floor) {
                    do {
                        o--;
                        n++;
                    } while (*o != '/');
                }
                p += 2;
                while (*p == '/')
                    p++;
                if ((size_t) (o - out) < searched && *p != '\0') {
                    searched = o - out;
                    *o = '\0';
                    int err = may_search(out);
                    if (err < 0)
                        return err;
                }
                continue;
            }
        }

        // Reserve the slash and terminating NUL (OpenMinis a4b5d7e3).
        if (n <= 1)
            return _ENAMETOOLONG;
        *o++ = '/'; n--;
        char *c = o;
        if (strcspn(p, "/") > COMPONENT_MAX)
            return _ENAMETOOLONG;
        // copy up to a slash or null
        while (*p != '/' && *p != '\0' && --n > 0)
            *o++ = *p++;
        // eat any slashes
        while (*p == '/')
            p++;

        if (n <= 0)
            return _ENAMETOOLONG;

        // A slash after the last name asks for a directory: a link there is
        // followed, except by the calls that make or remove the name, which
        // answer ENOTDIR for a link below.
        bool last = *p == '\0';
        bool wants_dir = *(p - 1) == '/';
        bool keep_link = last && (flags & N_SYMLINK_NOFOLLOW) &&
            (!wants_dir || (flags & (N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE)));
        if (!keep_link || wants_dir) {
            // this buffer is used to store the path that we're readlinking, then
            // if it turns out to point to a symlink it's reused as the buffer
            // passed to the next path_normalize call
            char possible_symlink[MAX_PATH];
            *o = '\0';
            strcpy(possible_symlink, out);
            int mount_flags;
            bool mount_point;
            struct mount *mount = mount_lookup_step(possible_symlink, &mount_flags, &mount_point);
            assert(path_is_normalized(possible_symlink));
            int res = _EINVAL;
            struct statbuf stat;
            int stat_err = _ENOSYS;
            // A mount point is a directory; its file system is not asked.
            bool read_link = mount->fs->readlink && !keep_link && !mount_point;
            if (mount->fs == &fakefs) {
                // Both answers at once.
                res = fakefs_step(mount, possible_symlink, read_link ? c : NULL, MAX_PATH - (c - out), &stat);
                stat_err = res == _EINVAL ? 0 : res;
            } else if (read_link) {
                res = mount->fs->readlink(mount, possible_symlink, c, MAX_PATH - (c - out));
            }
            if (res >= 0) {
                int denied = may_follow_link(mount, possible_symlink);
                if ((flags & N_NO_SYMLINKS) || (mount_flags & MS_NOSYMFOLLOW_) ||
                        ((flags & N_NO_MAGICLINKS) && is_magic_link(mount, possible_symlink)))
                    denied = _ELOOP;
                bool open_file = false;
                if (denied == 0 && last && !wants_dir && (size_t) res < MAX_PATH - (size_t) (c - out)) {
                    c[res] = '\0';
                    open_file = ends_at_open_file(mount, possible_symlink, c);
                }
                mount_release(mount);
                if (denied < 0)
                    return denied;
                if (open_file)
                    return _ENOENT;
                if (levels++ >= MAX_SYMLINKS)
                    return _ELOOP;
                // readlink does not null terminate. A full-buffer result leaves
                // no room for the terminator in out/possible_symlink.
                size_t link_room = MAX_PATH - (size_t)(c - out);
                if ((size_t)res >= link_room)
                    return _ENAMETOOLONG;
                c[res] = '\0';
                // A link in a directory goes on from there: it has been
                // walked to. One from the root starts anew.
                size_t dir_len = *c == '/' ? 0 : c - out;
                // if we should restart from the root, copy down
                if (*c == '/' && (flags & N_BENEATH))
                    return _EXDEV;
                if (*c == '/') {
                    if (root_path && *root_path) {
                        size_t root_len = strlen(root_path), link_len = strlen(c);
                        if (root_len + link_len >= MAX_PATH) return _ENAMETOOLONG;
                        // c points inside out; move the link before the prefix.
                        memmove(out + root_len, c, link_len + 1);
                        memcpy(out, root_path, root_len);
                    } else {
                        memmove(out, c, strlen(c) + 1);
                    }
                }
                size_t out_len = strlen(out);
                size_t rest_len = strlen(p);
                // A slash after the link asks for a directory at its end.
                bool have_rest = rest_len != 0 || wants_dir;
                if (out_len + (have_rest ? 1 + rest_len : 0) >= MAX_PATH)
                    return _ENAMETOOLONG;
                char *expanded_path = possible_symlink;
                memcpy(expanded_path, out, out_len + 1);
                if (have_rest) {
                    expanded_path[out_len] = '/';
                    memcpy(expanded_path + out_len + 1, p, rest_len + 1);
                }
                strcpy(expanded, expanded_path);
                at_path = NULL;
                if (dir_len != 0) {
                    expanded[dir_len - 1] = '\0';
                    at_path = expanded;
                }
                path = expanded + dir_len;
                goto restart;
            }

            // What a slash follows is a directory, and it can be searched
            // when something comes after the slash, "." and ".." too. The last
            // name may be missing: the call may be one that makes it.
            if (wants_dir) {
                int err = mount->fs == &fakefs ? stat_err : mount->fs->stat(mount, possible_symlink, &stat);
                mount_release(mount);
                if (err < 0 && !last && missing == 0) {
                    missing = o - out;
                    missing_err = err;
                }
                if (err >= 0 && !S_ISDIR(stat.mode))
                    return _ENOTDIR;
                if (err >= 0 && !last && (err = access_check(&stat, AC_X)) < 0)
                    return err;
            } else {
                mount_release(mount);
            }
        }
    }

    *o = '\0';
    if (missing != 0 && (size_t) (o - out) == missing) {
        int err = walk_from_missing(out, missing_err);
        if (err < 0)
            return err;
    }
    assert(path_is_normalized(out));
    if ((flags & N_NO_XDEV) && !same_mount(start, out))
        return _EXDEV;

    if (flags & (N_PARENT_DIR_WRITE | N_PARENT_DIR_REMOVE))
        return check_parent_write(out, flags);
    return 0;
}

int path_normalize(struct fd *at, const char *path, char *out, int flags) {
    // Without a task, as when the app could not open the root, there is no path.
    if (strcmp(path, "") == 0 || current == NULL)
        return _ENOENT;

    // start with root or cwd, depending on whether it starts with a slash;
    // held while its path is read, as a chdir or chroot in another thread
    // drops the table's reference
    struct fd *held = NULL;
    lock(&current->fs->lock);
    if (path[0] == '/')
        at = held = current->fs->root;
    else if (at == AT_PWD)
        at = held = current->fs->pwd;
    if (held != NULL && !IS_ERR(held))
        fd_retain(held);
    else
        held = NULL;
    unlock(&current->fs->lock);
    if (at == NULL && path[0] != '/')
        return _EBADF;
    if (at != NULL && IS_ERR(at))
        return PTR_ERR(at);

    // Only a directory can be started from. (The working directory and the
    // root always are one.)
    if (at != NULL && held == NULL && !S_ISDIR(at->type))
        return _ENOTDIR;
    char at_path[MAX_PATH];
    if (at != NULL) {
        int err = generic_getpath(at, at_path);
        if (held != NULL)
            fd_close(held);
        if (err < 0)
            return err;
        // A descriptor with no place in the file system (a socket, a pipe)
        // names no directory to start from.
        if (!path_is_normalized(at_path))
            return _ENOTDIR;
    }

    return __path_normalize(at != NULL ? at_path : NULL, path, out, flags, NULL);
}

int path_normalize_in_fs(struct fs_info *fs, struct fd *at,
        const char *path, char *out, int flags) {
    if (!fs || !path || !*path) return _ENOENT;
    // Context callers hold a private retained snapshot; never swap current->fs.
    struct fd *root = fs->root;
    if (path[0] == '/') at = root;
    else if (at == AT_PWD) at = fs->pwd;
    if (!root || !at || IS_ERR(root) || IS_ERR(at)) return _EBADF;
    char root_path[MAX_PATH], at_path[MAX_PATH];
    int err = generic_getpath(root, root_path);
    if (err < 0) return err;
    err = generic_getpath(at, at_path);
    if (err < 0) return err;
    if (!strcmp(root_path, "/")) root_path[0] = '\0';
    size_t n = strlen(root_path);
    if (strncmp(at_path, root_path, n) || (at_path[n] && at_path[n] != '/'))
        return _EXDEV;
    return __path_normalize(at_path, path, out, flags, root_path);
}

int path_normalize_how(struct fd *at, const char *path, char *out, int flags, bool in_root) {
    if (!in_root && !(flags & N_BENEATH))
        return path_normalize(at, path, out, flags);
    if (path[0] == '\0')
        return _ENOENT;
    if (path[0] == '/' && !in_root)
        return _EXDEV;
    struct fd *held = NULL;
    if (at == AT_PWD) {
        lock(&current->fs->lock);
        at = held = fd_retain(current->fs->pwd);
        unlock(&current->fs->lock);
    }
    char base[MAX_PATH];
    int err = S_ISDIR(at->type) ? generic_getpath(at, base) : _ENOTDIR;
    if (held != NULL)
        fd_close(held);
    if (err < 0)
        return err;
    if (strcmp(base, "/") == 0)
        base[0] = '\0';
    return __path_normalize(base, path, out, flags, base);
}


bool path_is_normalized(const char *path) {
    while (*path != '\0') {
        if (*path != '/')
            return false;
        path++;
        if (*path == '/')
            return false;
        while (*path != '/' && *path != '\0')
            path++;
    }
    return true;
}

bool path_next_component(const char **path, char *component, int *err) {
    const char *p = *path;
    if (*p == '\0')
        return false;

    assert(*p == '/');
    p++;
    char *c = component;
    while (*p != '/' && *p != '\0') {
        *c++ = *p++;
        if (c - component >= MAX_NAME) {
            *err = _ENAMETOOLONG;
            return false;
        }
    }
    *c = '\0';
    *path = p;
    return true;
}
