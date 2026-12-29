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

// === MOUNT CACHE: Thread-local cache for mount lookups ===
// Most file operations use the same mount point (e.g., realfs at "/")
// Caching the last lookup can save repeated list traversals
static __thread struct mount *last_mount_cache = NULL;
static __thread uint64_t mount_cache_version = 0;
static uint64_t global_mount_version = 0;  // Incremented on mount/umount

// Check if cached mount is valid for given path
static inline bool mount_cache_check(struct mount *cached, const char *path) {
    if (cached == NULL)
        return false;

    // Check if mount table changed (mount/umount invalidates cache)
    if (mount_cache_version != global_mount_version)
        return false;

    // Check if path is under cached mount point
    size_t n = strlen(cached->point);
    if (n == 0) {
        // Root mount: only cache if path doesn't start with any other mount point
        // For now, don't cache root mount lookups since they're ambiguous
        return false;
    }
    return (strncmp(path, cached->point, n) == 0 &&
            (path[n] == '/' || path[n] == '\0'));
}

struct mount *mount_find(char *path) {
    assert(path_is_normalized(path));

    // === FAST PATH: Check thread-local cache ===
    // Checked under mounts_lock: the cached mount may have been unmounted and
    // freed, which only the version, changed under the same lock, tells.
    lock(&mounts_lock);
    struct mount *cached = last_mount_cache;
    if (mount_cache_check(cached, path)) {
        // Cache hit - just increment refcount
        cached->refcount++;
        unlock(&mounts_lock);
        return cached;
    }

    // === SLOW PATH: Full mount table search ===
    struct mount *mount = NULL;
    assert(!list_empty(&mounts)); // this would mean there's no root FS mounted
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (strncmp(path, mount->point, n) == 0 && (path[n] == '/' || path[n] == '\0')) {
            break;
        }
    }
    mount->refcount++;

    // Update cache
    last_mount_cache = mount;
    mount_cache_version = global_mount_version;

    unlock(&mounts_lock);
    return mount;
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

static void mount_free(struct mount *mount) {
    if (mount->fs->umount)
        mount->fs->umount(mount);
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free(mount);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    bool last = --mount->refcount == 0 && mount->detached;
    unlock(&mounts_lock);
    if (last)
        mount_free(mount);
}

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    struct mount *new_mount = malloc(sizeof(struct mount));
    if (new_mount == NULL)
        return _ENOMEM;
    new_mount->point = strdup(point);
    new_mount->source = strdup(source);
    new_mount->info = strdup(info);
    new_mount->flags = flags;
    new_mount->fs = fs;
    new_mount->data = NULL;
    new_mount->refcount = 0;
    new_mount->detached = false;
    static _Atomic unsigned next_mount_id = 1;
    new_mount->id = next_mount_id++;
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

    // the list must stay in descending order of mount point length
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strlen(mount->point) <= strlen(new_mount->point))
            break;
    }
    list_add_before(&mount->mounts, &new_mount->mounts);

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int mount_remove(struct mount *mount) {
    if (mount->refcount != 0)
        return _EBUSY;

    list_remove(&mount->mounts);
    // Invalidate all mount caches
    global_mount_version++;
    mount_free(mount);
    return 0;
}

// Takes the mount off the list. Without references it is freed now, else by
// the mount_release that drops the last one.
static void mount_detach(struct mount *mount) {
    list_remove(&mount->mounts);
    global_mount_version++;
    if (mount->refcount == 0)
        mount_free(mount);
    else
        mount->detached = true;
}

// Whether other mounts lie below this mount's mount point.
static bool mount_has_submounts(struct mount *mount) {
    size_t n = strlen(mount->point);
    struct mount *other;
    list_for_each_entry(&mounts, other, mounts) {
        if (other != mount && strncmp(other->point, mount->point, n) == 0 && other->point[n] == '/')
            return true;
    }
    return false;
}

#define MNT_FORCE_ 1
#define MNT_DETACH_ 2

int do_umount(const char *point, int flags) {
    struct mount *mount;
    bool found = false;
    // The first match is the mount made last on this point.
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(point, mount->point) == 0) {
            found = true;
            break;
        }
    }
    if (!found)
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
    // A lazy unmount takes the mounts below this one with it.
    size_t n = strlen(mount->point);
    struct mount *other, *tmp;
    list_for_each_entry_safe(&mounts, other, tmp, mounts) {
        if (other != mount && strncmp(other->point, mount->point, n) == 0 && other->point[n] == '/')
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

#define MS_SUPPORTED (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_|MS_SILENT_)
#define MS_FLAGS (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_)

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    char source[MAX_PATH];
    if (user_read_string(source_addr, source, sizeof(source)))
        return _EFAULT;
    char point_raw[MAX_PATH];
    int path_err = user_read_path(point_addr, point_raw, sizeof(point_raw));
    if (path_err < 0)
        return path_err;
    char data[MAX_PATH] = "";
    if (data_addr != 0) {
        if (user_read_string(data_addr, data, sizeof(data)))
            return _EFAULT;
    }
    char type[100];
    if (user_read_string(type_addr, type, sizeof(type)))
        return _EFAULT;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x, \"%s\")", source, point_raw, type, flags, data_addr != 0 ? data : NULL);
    // Root only, every file system type (FUSE too), as on Linux without
    // a set-user-ID helper: a mount can replace what any path names.
    if (!superuser())
        return _EPERM;
    if (strncmp(type, "fuse.", 5) == 0)
        type[4] = '\0'; // libfuse passes "fuse.<subtype>"

    if (flags & ~MS_SUPPORTED) {
        FIXME("missing mount flags %#x", flags & ~MS_SUPPORTED);
        return _EINVAL;
    }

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
        return _EINVAL;
    // Before anything of the file system runs: its mount may wait for the
    // user, and it must not be asked for at all.
    if (fs_flags & FS_APP_ONLY)
        return _EPERM;

    struct statbuf stat;
    int err = generic_statat(AT_PWD, point_raw, &stat, true);
    if (err < 0)
        return err;
    if (!S_ISDIR(stat.mode))
        return _ENOTDIR;

    char point[MAX_PATH];
    err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    // Only this path is checked against the app's host directory policy;
    // mounts the app makes itself call do_mount directly.
    realfs_mounting_for_guest = fs == &realfs;
    err = do_mount(fs, source, point, data, flags & MS_FLAGS);
    realfs_mounting_for_guest = false;
    unlock(&mounts_lock);
    return err;
}

#define UMOUNT_NOFOLLOW_ 8

// do_umount found the mount busy. As on Linux, inotify watches do not keep
// it busy: when they hold every reference, they get IN_UNMOUNT and
// IN_IGNORED, which drops their references, and the unmount goes ahead.
// Called and returns with mounts_lock held; drops it meanwhile (the
// watches' references are released under it), holding a reference.
static int umount_watched(const char *point) {
    struct mount *mount;
    bool found = false;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(point, mount->point) == 0) {
            found = true;
            break;
        }
    }
    if (!found || mount->point[0] == '\0' || mount->refcount == 0 || mount_has_submounts(mount) ||
            fsnotify_mount_watch_refs(mount) != mount->refcount)
        return _EBUSY;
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
    if (err == _EINVAL) {
        // Not a mount point. A missing target is ENOENT; path_normalize
        // accepts it.
        struct statbuf stat;
        int missing = generic_statat(AT_PWD, target_raw, &stat, !(flags & UMOUNT_NOFOLLOW_));
        if (missing < 0)
            err = missing;
    }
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
