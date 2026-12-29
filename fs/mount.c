#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "fs/path.h"
#include "fs/proc.h"
#include "fs/real.h"

#define MAX_FILESYSTEMS 10
static struct {
    const struct fs_ops *fs;
    unsigned flags;
} filesystems[MAX_FILESYSTEMS] = {
    {&realfs, 0},
    {&procfs, 0},
    {&devptsfs, 0},
    {&tmpfs, 0},
    {&fusefs, 0},
};

void fs_register_flags(const struct fs_ops *fs, unsigned flags) {
    for (unsigned i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i].fs == NULL) {
            filesystems[i].fs = fs;
            filesystems[i].flags = flags;
            return;
        }
    }
    assert(!"reached filesystem limit");
}

// Mounting these presents the Files folder picker and serves the picked host
// folder: a guest program must not be able to ask for that.
static const char *const app_only_filesystems[] = {"ios", "ios-unsafe"};

void fs_register(const struct fs_ops *fs) {
    unsigned flags = 0;
    for (size_t i = 0; i < sizeof(app_only_filesystems) / sizeof(app_only_filesystems[0]); i++) {
        if (strcmp(fs->name, app_only_filesystems[i]) == 0)
            flags |= FS_APP_ONLY;
    }
    fs_register_flags(fs, flags);
}

// Bounds the walks of the mount list, every path lookup among them (Linux
// allows 100000 mounts).
#define MOUNTS_MAX 4096

// What follows point in path when path is point or lies below it, else NULL.
static const char *path_below(const char *path, const char *point) {
    size_t n = strlen(point);
    return strncmp(path, point, n) == 0 && (path[n] == '/' || path[n] == '\0') ? path + n : NULL;
}

// What every path is on when no root file system could be mounted: the app
// still runs then, to say so, and finds nothing at any path.
static int nothing_stat(struct mount *UNUSED(mount), const char *UNUSED(path), struct statbuf *UNUSED(stat)) {
    return _ENOENT;
}
static struct fd *nothing_open(struct mount *UNUSED(mount), const char *UNUSED(path), int UNUSED(flags),
        int UNUSED(mode)) {
    return ERR_PTR(_ENOENT);
}
static int nothing_statfs(struct mount *UNUSED(mount), struct statfsbuf *UNUSED(stat)) {
    return _ENOENT;
}
static const struct fs_ops nothing = {
    .name = "none", .stat = nothing_stat, .open = nothing_open, .statfs = nothing_statfs,
};
static struct mount no_root = {.point = "", .source = "", .info = "", .fs = &nothing, .flags = MS_READONLY_,
    .sb_readonly = true, .locked_flags = MS_READONLY_};

// The mount a path is on. The list has the newest mount first, and a mount
// hides what was mounted on its mount point or below it before: the first one
// that covers the path is it. mounts_lock held.
static struct mount *mount_covering(const char *path) {
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        if (path_below(path, mount->point) != NULL)
            return mount;
    }
    return &no_root;
}

// The mount whose operations serve this one.
static struct mount *mount_origin(struct mount *mount) {
    return mount->origin != NULL ? mount->origin : mount;
}

struct mount *mount_find(char *path) {
    assert(path_is_normalized(path));
    lock(&mounts_lock);
    struct mount *mount = mount_covering(path);
    mount->refcount++;
    unlock(&mounts_lock);
    return mount;
}

static struct mount *lookup(char *path, struct mount **at, int *flags, bool *is_root) {
    assert(path_is_normalized(path));
    lock(&mounts_lock);
    struct mount *mount = mount_covering(path);
    const char *rest = path_below(path, mount->point);
    if (is_root != NULL)
        *is_root = *rest == '\0';
    if (flags != NULL)
        *flags = mount->flags;
    const char *root = mount->root != NULL ? mount->root : "";
    size_t root_len = strlen(root), rest_len = strlen(rest);
    if (root_len + rest_len < MAX_PATH) {
        memmove(path + root_len, rest, rest_len + 1);
        memcpy(path, root, root_len);
    } else {
        // Longer than any path: a name no file system takes stands for it.
        path[0] = '/';
        memset(path + 1, 'x', MAX_PATH - 2);
        path[MAX_PATH - 1] = '\0';
    }
    struct mount *origin = mount_origin(mount);
    origin->refcount++;
    if (at != NULL) {
        mount->refcount++;
        *at = mount;
    }
    unlock(&mounts_lock);
    return origin;
}

struct mount *mount_lookup(char *path, struct mount **at) {
    return lookup(path, at, NULL, NULL);
}

struct mount *mount_lookup_step(char *path, int *flags, bool *is_root) {
    return lookup(path, NULL, flags, is_root);
}

struct mount *find_mount_and_trim_path(char *path) {
    return lookup(path, NULL, NULL, NULL);
}

struct mount *fd_mount(struct fd *fd) {
    return fd->bind != NULL ? fd->bind : fd->mount;
}

bool contains_mount_point(const char *path) {
    lock(&mounts_lock);
    struct mount *on = mount_covering(path), *mount;
    bool found = strcmp(on->point, path) == 0;
    // Older mounts below the path are hidden by the one it is on.
    list_for_each_entry(&mounts, mount, mounts) {
        if (found || mount == on)
            break;
        found = path_below(mount->point, path) != NULL;
    }
    unlock(&mounts_lock);
    return found;
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

static void mount_free_one(struct mount *mount) {
    if (mount->origin == NULL && mount->fs->umount)
        mount->fs->umount(mount);
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free((void *) mount->root);
    free(mount);
}

// Unmounted file systems that only inotify watches still hold, each with a
// reference of this list: watches do not keep one, so they end.
static struct list watched_only = LIST_INITIALIZER(watched_only);

// Puts a mount off the list of mounts on that one if it belongs there.
// mounts_lock held.
static void mount_check_watched(struct mount *mount) {
    if (mount->detached && mount->refcount > 0 && fsnotify_mount_watch_refs(mount) == mount->refcount) {
        mount->refcount++;
        list_add_tail(&watched_only, &mount->mounts);
    }
}

// Ends those watches, with IN_UNMOUNT and IN_IGNORED. mounts_lock not held.
static void mounts_end_watched(void) {
    lock(&mounts_lock);
    while (!list_empty(&watched_only)) {
        struct mount *mount = list_first_entry(&watched_only, struct mount, mounts);
        list_remove(&mount->mounts);
        unlock(&mounts_lock);
        fsnotify_mount_unmounting(mount);
        mount_release(mount);
        lock(&mounts_lock);
    }
    unlock(&mounts_lock);
}

// Drops one reference; whether it was the last one of a mount off the list.
// mounts_lock held; mounts_end_watched has to follow without it.
static bool mount_put_locked(struct mount *mount) {
    if (--mount->refcount == 0)
        return mount->detached;
    mount_check_watched(mount);
    return false;
}

// Takes a bind mount's reference on its origin back: the origin, when that
// was the last thing that kept it. mounts_lock held.
static struct mount *mount_drop_origin(struct mount *mount) {
    struct mount *origin = mount->origin;
    if (origin == NULL)
        return NULL;
    origin->binds--;
    return mount_put_locked(origin) ? origin : NULL;
}

// mounts_lock held.
static void mount_free(struct mount *mount) {
    struct mount *origin = mount_drop_origin(mount);
    mount_free_one(mount);
    if (origin != NULL)
        mount_free_one(origin);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    bool last = mount_put_locked(mount);
    struct mount *origin = last ? mount_drop_origin(mount) : NULL;
    bool ends = !list_empty(&watched_only);
    unlock(&mounts_lock);
    if (ends)
        mounts_end_watched();
    if (last)
        mount_free_one(mount);
    if (origin != NULL)
        mount_free_one(origin);
}

bool mount_writable(struct mount *mount) {
    return !(mount->flags & MS_READONLY_) && !mount_origin(mount)->sb_readonly;
}

int mount_write_begin(struct mount *mount) {
    lock(&mounts_lock);
    bool writable = mount_writable(mount);
    if (writable) {
        mount->writers++;
        mount_origin(mount)->sb_writers++;
    }
    unlock(&mounts_lock);
    return writable ? 0 : _EROFS;
}

void mount_write_end(struct mount *mount) {
    lock(&mounts_lock);
    mount->writers--;
    mount_origin(mount)->sb_writers--;
    unlock(&mounts_lock);
}

// The names on their way (mount_names_begin), under mounts_lock.
static struct list changing_names = LIST_INITIALIZER(changing_names);
static cond_t names_changed = COND_INITIALIZER;

static bool paths_overlap(const char *a, const char *b) {
    return a != NULL && b != NULL && (path_below(a, b) != NULL || path_below(b, a) != NULL);
}

// mounts_lock held.
static bool names_changing(struct mount_names *names) {
    struct mount_names *other;
    list_for_each_entry(&changing_names, other, list) {
        if (other->origin == names->origin &&
                (paths_overlap(names->name, other->name) || paths_overlap(names->name, other->other) ||
                 paths_overlap(names->other, other->name) || paths_overlap(names->other, other->other)))
            return true;
    }
    return false;
}

int mount_names_begin(struct mount_names *names, struct mount *origin, const char *name, const char *other,
        bool name_goes) {
    *names = (struct mount_names) {.origin = origin, .name = name, .other = other};
    lock(&mounts_lock);
    int err = 0;
    // The daemon of a FUSE mount may keep a name on its way as long as it
    // likes, so there a signal ends the wait; elsewhere it is short.
    while (err == 0 && names_changing(names))
        err = origin->fs == &fusefs ? wait_for(&names_changed, &mounts_lock, NULL) :
            wait_for_ignore_signals(&names_changed, &mounts_lock, NULL);
    struct mount *mount;
    if (err == 0 && name_goes && origin->binds != 0) {
        // One that shows something below a directory needs no look: with that
        // in it, the directory is not removed or replaced.
        list_for_each_entry(&mounts, mount, mounts) {
            if (mount->origin == origin && mount->root != NULL && mount->root[0] != '\0' &&
                    strcmp(mount->root, name) == 0) {
                err = _EBUSY;
                break;
            }
        }
    }
    if (err == 0)
        list_add(&changing_names, &names->list);
    unlock(&mounts_lock);
    return err;
}

void mount_names_end(struct mount_names *names) {
    lock(&mounts_lock);
    list_remove(&names->list);
    notify(&names_changed);
    unlock(&mounts_lock);
}

// The path with the part from at or below replaced, or NULL.
static char *path_moved(const char *path, const char *from, const char *to) {
    const char *rest = path_below(path, from);
    if (rest == NULL || strlen(to) + strlen(rest) >= MAX_PATH)
        return NULL;
    char *moved = malloc(strlen(to) + strlen(rest) + 1);
    if (moved != NULL)
        strcat(strcpy(moved, to), rest);
    return moved;
}

void mounts_renamed(struct mount *origin, const char *src, const char *dst, bool exchange) {
    lock(&mounts_lock);
    struct mount *mount;
    if (origin->binds != 0) {
        list_for_each_entry(&mounts, mount, mounts) {
            if (mount->origin != origin || mount->root == NULL)
                continue;
            char *moved = path_moved(mount->root, src, dst);
            if (moved == NULL && exchange)
                moved = path_moved(mount->root, dst, src);
            if (moved != NULL) {
                free((void *) mount->root);
                mount->root = moved;
            }
        }
    }
    unlock(&mounts_lock);
}

static struct mount *mount_new(const struct fs_ops *fs, const char *source, const char *point, const char *info,
        int flags) {
    struct mount *mount = calloc(1, sizeof(struct mount));
    if (mount == NULL)
        return NULL;
    mount->point = strdup(point);
    mount->source = strdup(source);
    mount->info = strdup(info);
    if (mount->point == NULL || mount->source == NULL || mount->info == NULL) {
        free((void *) mount->point);
        free((void *) mount->source);
        free((void *) mount->info);
        free(mount);
        return NULL;
    }
    mount->flags = flags;
    mount->fs = fs;
    static _Atomic unsigned next_mount_id = 1;
    mount->id = next_mount_id++;
    return mount;
}

// The flags of the app's own mounts a guest's remount may not take away.
#define MS_LOCKABLE (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_)

static int mount_make(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags,
        bool by_guest) {
    // Those of a guest are added afterwards: the ones there before are the
    // file system's own.
    struct mount *new_mount = mount_new(fs, source, point, info, by_guest ? flags & ~MS_LOCKABLE : flags);
    if (new_mount == NULL)
        return _ENOMEM;
    if (fs->mount) {
        int err = fs->mount(new_mount);
        if (err < 0) {
            free((void *) new_mount->point);
            free((void *) new_mount->source);
            free((void *) new_mount->info);
            free(new_mount);
            return err;
        }
    }
    new_mount->sb_readonly = flags & MS_READONLY_;
    new_mount->locked_flags = new_mount->flags & MS_LOCKABLE;
    new_mount->flags |= flags;
    list_add(&mounts, &new_mount->mounts);
    return 0;
}

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    return mount_make(fs, source, point, info, flags, false);
}

// Takes the mount off the list. Without references it is freed now, else by
// the mount_release that drops the last one.
static void mount_detach(struct mount *mount) {
    list_remove(&mount->mounts);
    if (mount->refcount == 0) {
        mount_free(mount);
    } else {
        mount->detached = true;
        mount_check_watched(mount);
    }
}

int mount_remove(struct mount *mount) {
    // Bind mounts of it live on without it.
    if (mount->refcount != mount->binds)
        return _EBUSY;
    mount_detach(mount);
    return 0;
}

// Whether other mounts lie below this mount's mount point. Older ones there
// are not on it but hidden by it.
static bool mount_has_submounts(struct mount *mount) {
    struct mount *other;
    list_for_each_entry(&mounts, other, mounts) {
        if (other == mount)
            break;
        if (path_below(other->point, mount->point) != NULL)
            return true;
    }
    return false;
}

#define MNT_FORCE_ 1
#define MNT_DETACH_ 2

int do_umount(const char *point, int flags) {
    struct mount *mount = mount_covering(point);
    if (strcmp(point, mount->point) != 0)
        return _EINVAL;
    // The root file system stays: every path resolves through it.
    if (mount->point[0] == '\0')
        return _EBUSY;
    if (!(flags & MNT_DETACH_)) {
        // MNT_FORCE only matters to network file systems.
        if (mount_has_submounts(mount))
            return _EBUSY;
        return mount_remove(mount);
    }
    // A lazy unmount takes the mounts below this one with it. The point is
    // the mount's own string, freed with it, so the mount goes last.
    struct mount *other, *tmp;
    list_for_each_entry_safe(&mounts, other, tmp, mounts) {
        if (other == mount)
            break;
        if (path_below(other->point, mount->point) != NULL)
            mount_detach(other);
    }
    mount_detach(mount);
    return 0;
}

// Parse a comma-separated mount option list for an exact flag token.
bool mount_param_flag(const char *info, const char *flag) {
    size_t flag_len = strlen(flag);
    while (*info != '\0') {
        size_t token_len = strcspn(info, ",");
        if (token_len == flag_len && strncmp(info, flag, flag_len) == 0)
            return true;
        info += token_len;
        if (*info == ',')
            info++;
    }
    return false;
}

// Flags of a mount, as opposed to those that say what mount(2) is to do.
#define MS_FLAGS (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_|MS_NOSYMFOLLOW_|MS_NOATIME_|MS_NODIRATIME_|MS_RELATIME_)
#define MS_ATIME_FLAGS (MS_NOATIME_|MS_NODIRATIME_|MS_RELATIME_)
#define MS_PROPAGATION (MS_UNBINDABLE_|MS_PRIVATE_|MS_SLAVE_|MS_SHARED_)
// Taken and without an effect here, as on the Linux file systems that keep
// everything in memory: every write goes to the host as it is made.
#define MS_IGNORED (MS_SYNCHRONOUS_|MS_DIRSYNC_|MS_MANDLOCK_|MS_SILENT_|MS_I_VERSION_|MS_LAZYTIME_|MS_STRICTATIME_)
#define MS_SUPPORTED (MS_FLAGS|MS_IGNORED|MS_PROPAGATION|MS_REMOUNT_|MS_BIND_|MS_MOVE_|MS_REC_)
// Programs written for Linux before 2.4 put this in the upper half.
#define MS_MAGIC 0xc0ed0000u

// As on Linux: relatime unless something else is asked for.
static int mount_flags(dword_t flags) {
    int kept = flags & MS_FLAGS;
    if (kept & MS_NOATIME_)
        kept &= ~MS_RELATIME_;
    else if (!(flags & MS_STRICTATIME_))
        kept |= MS_RELATIME_;
    return kept;
}

// The mount mounted on exactly this path, or NULL. mounts_lock held.
static struct mount *mount_on(const char *path) {
    struct mount *mount = mount_covering(path);
    return strcmp(mount->point, path) == 0 ? mount : NULL;
}

static int mount_remount(const char *point, dword_t flags, const char *data) {
    struct mount *mount = mount_on(point);
    if (mount == NULL)
        return _EINVAL;
    int kept = mount_flags(flags);
    if (!(flags & (MS_ATIME_FLAGS | MS_STRICTATIME_)))
        kept = (kept & ~MS_ATIME_FLAGS) | (mount->flags & MS_ATIME_FLAGS);
    if (mount->locked_flags & MS_READONLY_ & ~kept)
        return _EPERM;
    kept |= mount->locked_flags;
    struct mount *origin = mount_origin(mount);
    if (flags & MS_BIND_) {
        if ((kept & MS_READONLY_) && !(mount->flags & MS_READONLY_) && mount->writers != 0)
            return _EBUSY;
        mount->flags = kept;
        return 0;
    }
    // A bind mount of what the app mounted read-only leaves that as it is.
    if (origin->locked_flags & MS_READONLY_ & ~kept)
        return _EPERM;
    if ((kept & MS_READONLY_) && !origin->sb_readonly && origin->sb_writers != 0)
        return _EBUSY;
    if (mount->fs->remount != NULL && data[0] != '\0') {
        char *info = strdup(data);
        if (info == NULL)
            return _ENOMEM;
        int err = mount->fs->remount(origin, info);
        if (err < 0) {
            free(info);
            return err;
        }
        free((void *) origin->info);
        origin->info = info;
    }
    origin->sb_readonly = kept & MS_READONLY_;
    mount->flags = kept;
    return 0;
}

// All mounts are private: no other mount namespace, and no mount passes what
// is mounted below it on to another. Asked for just that, there is nothing to
// do (a mount that has no peers is private as MS_SLAVE too).
static int mount_change_type(const char *point, dword_t flags) {
    dword_t type = flags & ~(dword_t) (MS_REC_ | MS_SILENT_);
    if (type != MS_PRIVATE_ && type != MS_SLAVE_)
        return _EINVAL;
    lock(&mounts_lock);
    int err = mount_on(point) != NULL ? 0 : _EINVAL;
    unlock(&mounts_lock);
    return err;
}

// A mount on point of what source shows at rest below its root, not on the
// list yet. mounts_lock held.
static struct mount *mount_clone(struct mount *source, const char *rest, const char *point) {
    struct mount *origin = mount_origin(source);
    const char *root = source->root != NULL ? source->root : "";
    struct mount *mount = mount_new(source->fs, source->source, point, origin->info, source->flags);
    if (mount == NULL)
        return NULL;
    char *shown = malloc(strlen(root) + strlen(rest) + 1);
    if (shown == NULL) {
        mount_free_one(mount);
        return NULL;
    }
    mount->root = strcat(strcpy(shown, root), rest);
    mount->locked_flags = source->locked_flags;
    mount->origin = origin;
    origin->refcount++;
    origin->binds++;
    return mount;
}

static int mount_bind(const char *source, const char *point, bool recursive) {
    struct mount *on = mount_covering(source), *mount;
    // The mounts below the source, newest first, as they are listed.
    size_t count = 0, total = 0, made = 0;
    list_for_each_entry(&mounts, mount, mounts)
        total++;
    list_for_each_entry(&mounts, mount, mounts) {
        if (mount == on)
            break;
        if (recursive && path_below(mount->point, source) != NULL)
            count++;
    }
    if (total + count + 1 > MOUNTS_MAX)
        return _ENOSPC;
    struct mount **clones = calloc(count + 1, sizeof(*clones));
    char *target = malloc(MAX_PATH);
    if (clones == NULL || target == NULL) {
        free(clones);
        free(target);
        return _ENOMEM;
    }
    int err = 0;
    list_for_each_entry(&mounts, mount, mounts) {
        const char *rest = mount == on ? "" : recursive ? path_below(mount->point, source) : NULL;
        if (rest != NULL) {
            if ((size_t) snprintf(target, MAX_PATH, "%s%s", point, rest) >= MAX_PATH) {
                err = _ENAMETOOLONG;
                break;
            }
            clones[made] = mount_clone(mount, mount == on ? path_below(source, on->point) : "", target);
            if (clones[made] == NULL) {
                err = _ENOMEM;
                break;
            }
            made++;
        }
        if (mount == on)
            break;
    }
    free(target);
    // The oldest goes on the list first.
    while (made-- > 0) {
        if (err < 0)
            mount_free(clones[made]);
        else
            list_add(&mounts, &clones[made]->mounts);
    }
    free(clones);
    return err;
}

static int mount_move(const char *source, const char *point) {
    struct mount *moved = mount_on(source), *mount, *tmp;
    if (moved == NULL || source[0] == '\0')
        return _EINVAL;
    if (path_below(point, source) != NULL)
        return _ELOOP;
    // The app finds a folder it mounted by the mount point.
    for (size_t i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i].fs == moved->fs && (filesystems[i].flags & FS_APP_ONLY))
            return _EPERM;
    }
    // The mount and those on it, with their new mount points, before anything
    // is changed.
    size_t count = 1, n = 0;
    list_for_each_entry(&mounts, mount, mounts) {
        if (mount == moved)
            break;
        if (path_below(mount->point, source) != NULL)
            count++;
    }
    struct {
        struct mount *mount;
        char *point;
    } *all = calloc(count, sizeof(*all));
    if (all == NULL)
        return _ENOMEM;
    int err = 0;
    list_for_each_entry_safe(&mounts, mount, tmp, mounts) {
        const char *rest = path_below(mount->point, source);
        if (rest != NULL) {
            all[n].mount = mount;
            all[n].point = path_moved(mount->point, source, point);
            if (all[n].point == NULL) {
                err = strlen(point) + strlen(rest) >= MAX_PATH ? _ENAMETOOLONG : _ENOMEM;
                break;
            }
            n++;
        }
        if (mount == moved)
            break;
    }
    // Moved, they are the newest, in the order they had.
    while (n-- > 0) {
        if (err < 0) {
            free(all[n].point);
            continue;
        }
        list_remove(&all[n].mount->mounts);
        list_add(&mounts, &all[n].mount->mounts);
        free((void *) all[n].mount->point);
        all[n].mount->point = all[n].point;
    }
    free(all);
    return err;
}

// MS_BIND: what has the name when the mount is listed is what was looked at,
// as the name is kept from changing meanwhile.
static int mount_bind_name(const char *source_raw, const char *point, bool point_is_dir, bool recursive) {
    char source[MAX_PATH], name[MAX_PATH];
    int err = _EBUSY;
    // Again when the path came to lead elsewhere before its name was kept.
    for (int tries = 0; tries < 100; tries++) {
        err = path_normalize(AT_PWD, source_raw, source, N_SYMLINK_FOLLOW);
        if (err < 0)
            return err;
        strcpy(name, source);
        struct mount *at, *origin = mount_lookup(name, &at);
        struct mount_names names;
        err = mount_names_begin(&names, origin, name, NULL, false);
        bool again = false;
        if (err == 0) {
            struct statbuf stat;
            err = origin->fs->stat != NULL ? origin->fs->stat(origin, name, &stat) : _EPERM;
            if (err >= 0) {
                lock(&mounts_lock);
                again = S_ISLNK(stat.mode) || mount_covering(source) != at;
                if (!again)
                    err = (bool) S_ISDIR(stat.mode) != point_is_dir ? _ENOTDIR : mount_bind(source, point, recursive);
                unlock(&mounts_lock);
            }
            mount_names_end(&names);
        }
        mount_release(at);
        mount_release(origin);
        if (!again)
            return err;
    }
    return _EBUSY;
}

// MS_BIND and MS_MOVE: a directory goes on a directory, anything else on a
// file that is no directory.
static int mount_existing(const char *source_raw, const char *point, bool point_is_dir, dword_t flags) {
    if (flags & MS_BIND_)
        return mount_bind_name(source_raw, point, point_is_dir, flags & MS_REC_);
    struct statbuf stat;
    int err = generic_statat(AT_PWD, source_raw, &stat, true);
    if (err < 0)
        return err;
    char source[MAX_PATH];
    err = path_normalize(AT_PWD, source_raw, source, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    lock(&mounts_lock);
    err = (bool) S_ISDIR(stat.mode) != point_is_dir ? _ENOTDIR : mount_move(source, point);
    unlock(&mounts_lock);
    return err;
}

// Reads a string mount(2) may be given NULL for, which then is "".
static int user_read_mount_string(addr_t addr, char *buf, size_t size) {
    buf[0] = '\0';
    return addr != 0 && user_read_string(addr, buf, size) ? _EFAULT : 0;
}

static int mount_for_guest(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    char type[100], source[MAX_PATH], data[MAX_PATH] = "";
    if (user_read_mount_string(type_addr, type, sizeof(type)) < 0 ||
            user_read_mount_string(source_addr, source, sizeof(source)) < 0)
        return _EFAULT;
    if ((flags & 0xffff0000u) == MS_MAGIC)
        flags &= 0xffff;
    // These calls take no options: what is there may be no string.
    bool takes_data = (flags & (MS_REMOUNT_ | MS_BIND_)) != (MS_REMOUNT_ | MS_BIND_) &&
        ((flags & MS_REMOUNT_) || !(flags & (MS_BIND_ | MS_MOVE_ | MS_PROPAGATION)));
    if (takes_data && user_read_mount_string(data_addr, data, sizeof(data)) < 0)
        return _EFAULT;
    char point_raw[MAX_PATH];
    int path_err = user_read_path(point_addr, point_raw, sizeof(point_raw));
    if (path_err < 0)
        return path_err;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x, \"%s\")", source, point_raw, type, flags, data);
    // Root only, every file system type (FUSE too), as on Linux without
    // a set-user-ID helper: a mount can replace what any path names.
    if (!superuser())
        return _EPERM;
    if (flags & ~MS_SUPPORTED) {
        FIXME("missing mount flags %#x", flags & ~MS_SUPPORTED);
        return _EINVAL;
    }

    struct statbuf stat;
    int err = generic_statat(AT_PWD, point_raw, &stat, true);
    // A FUSE mount whose daemon is gone can be remounted.
    if (err < 0 && !((flags & MS_REMOUNT_) && err == _ENOTCONN))
        return err;
    bool is_dir = err == 0 && S_ISDIR(stat.mode);
    char point[MAX_PATH];
    err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    // A descriptor in /proc that is open on such a link itself (O_PATH with
    // O_NOFOLLOW) leads to no place in a file system, only to that link.
    char link[MAX_PATH];
    int link_pid, link_fd, end = 0;
    if (path_normalize(AT_PWD, point_raw, link, N_SYMLINK_NOFOLLOW) == 0 &&
            sscanf(link, "/proc/%d/fd/%d%n", &link_pid, &link_fd, &end) == 2 && link[end] == '\0') {
        int fd_err;
        struct fd *fd FD_REF = task_fd_take(link_pid, link_fd, NULL, NULL, &fd_err);
        if (fd != NULL && S_ISLNK(fd->type))
            return _ENOENT;
    }

    if (flags & MS_REMOUNT_) {
        lock(&mounts_lock);
        err = mount_remount(point, flags, data);
        unlock(&mounts_lock);
        return err;
    }
    if (!(flags & MS_BIND_) && (flags & MS_PROPAGATION))
        return mount_change_type(point, flags);
    // What is mounted on the root would hide every file from every process:
    // Linux leaves those that are there already below it, which paths kept
    // as strings cannot do.
    bool on_root = point[0] == '\0';
    if (flags & (MS_BIND_ | MS_MOVE_)) {
        if (source[0] == '\0')
            return source_addr == 0 ? _EINVAL : _ENOENT;
        return on_root ? _EBUSY : mount_existing(source, point, is_dir, flags);
    }

    if (type[0] == '\0' && type_addr == 0)
        return _EINVAL;
    if (strncmp(type, "fuse.", 5) == 0)
        type[4] = '\0'; // libfuse passes "fuse.<subtype>"
    const struct fs_ops *fs = NULL;
    unsigned fs_flags = 0;
    for (size_t i = 0; i < sizeof(filesystems)/sizeof(filesystems[0]); i++) {
        if (filesystems[i].fs && (strcmp(filesystems[i].fs->name, type) == 0)) {
            fs = filesystems[i].fs;
            fs_flags = filesystems[i].flags;
            break;
        }
    }
    if (fs == NULL)
        return _ENODEV;
    // Before anything of the file system runs: its mount may wait for the
    // user, and it must not be asked for at all.
    if (fs_flags & FS_APP_ONLY)
        return _EPERM;
    if (!is_dir)
        return _ENOTDIR;
    if (on_root)
        return _EBUSY;

    lock(&mounts_lock);
    if (list_size(&mounts) >= MOUNTS_MAX) {
        unlock(&mounts_lock);
        return _ENOSPC;
    }
    // Only this path is checked against the app's host directory policy;
    // mounts the app makes itself call do_mount directly.
    realfs_mounting_for_guest = fs == &realfs;
    err = mount_make(fs, source, point, data, mount_flags(flags), true);
    realfs_mounting_for_guest = false;
    unlock(&mounts_lock);
    return err;
}

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    int err = mount_for_guest(source_addr, point_addr, type_addr, flags, data_addr);
    if (err == 0)
        proc_mounts_changed();
    return err;
}

#define UMOUNT_NOFOLLOW_ 8

// do_umount found the mount busy. As on Linux, inotify watches do not keep
// it busy: when they hold every reference, they get IN_UNMOUNT and
// IN_IGNORED, which drops their references, and the unmount goes ahead.
// Called and returns with mounts_lock held; drops it meanwhile (the
// watches' references are released under it), holding a reference.
static int umount_watched(const char *point) {
    struct mount *mount = mount_on(point);
    if (mount == NULL || mount->point[0] == '\0' || mount->refcount == mount->binds || mount_has_submounts(mount) ||
            fsnotify_mount_watch_refs(mount) != mount->refcount - mount->binds)
        return _EBUSY;
    // Where a bind mount still shows the file system, the watches stay until
    // that is unmounted too.
    if (mount->binds != 0) {
        mount_detach(mount);
        return 0;
    }
    mount->refcount++;
    unlock(&mounts_lock);
    fsnotify_mount_unmounting(mount);
    lock(&mounts_lock);
    mount->refcount--;
    if (mount->detached) {
        // A lazy unmount took it meanwhile; the last reference frees it.
        if (mount->refcount == 0) {
            unlock(&mounts_lock);
            mount_free(mount);
            lock(&mounts_lock);
        }
        return _EINVAL;
    }
    // Something else took a reference or mounted below it meanwhile.
    if (mount_has_submounts(mount))
        return _EBUSY;
    return mount_remove(mount);
}

dword_t sys_umount2(addr_t target_addr, dword_t flags) {
    char target_raw[MAX_PATH];
    int path_err = user_read_path(target_addr, target_raw, sizeof(target_raw));
    if (path_err < 0)
        return path_err;
    STRACE("umount2(\"%s\", %#x)", target_raw, flags);
    if (!superuser())
        return _EPERM;
    // MNT_EXPIRE (unmount only after two calls with no use between) is not
    // supported.
    if (flags & ~(MNT_FORCE_ | MNT_DETACH_ | UMOUNT_NOFOLLOW_))
        return _EINVAL;
    char target[MAX_PATH];
    int err = path_normalize(AT_PWD, target_raw, target,
            flags & UMOUNT_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    // The mounted file system is not asked anything, as on Linux: a FUSE
    // mount whose daemon is gone or stuck must still unmount.
    lock(&mounts_lock);
    err = do_umount(target, flags);
    if (err == _EBUSY && !(flags & MNT_DETACH_))
        err = umount_watched(target);
    unlock(&mounts_lock);
    mounts_end_watched();
    if (err == _EINVAL) {
        // Not a mount point. A missing target is ENOENT; path_normalize
        // accepts it.
        struct statbuf stat;
        int missing = generic_statat(AT_PWD, target_raw, &stat, !(flags & UMOUNT_NOFOLLOW_));
        if (missing < 0)
            err = missing;
    }
    if (err == 0)
        proc_mounts_changed();
    return err;
}

struct list mounts = {&mounts, &mounts};
lock_t mounts_lock = LOCK_INITIALIZER;

int proc_show_filesystems(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    for (size_t i = 0; i < sizeof(filesystems) / sizeof(filesystems[0]); i++) {
        // None of them is made on a block device.
        if (filesystems[i].fs != NULL)
            proc_printf(buf, "nodev\t%s\n", filesystems[i].fs->name);
    }
    return 0;
}
