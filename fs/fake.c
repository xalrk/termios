#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // statx, for the birth time of files under bind mounts
#endif
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sqlite3.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#ifdef __APPLE__
#include <sys/attr.h>
#endif

#include "debug.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/inode.h"
#include "fs/real.h"
#include "kernel/fsnotify.h"
#include "platform/platform.h"
#define ISH_INTERNAL
#include "fs/fake.h"

// TODO document database

/* ===== Bind Mount Support =====
 * Allows redirecting fakefs paths to external host directories via symlinks.
 * Files under bind-mounted paths get auto-created meta.db entries on access.
 * This avoids the need to copy files into the fakefs data/ directory. */

#define FAKEFS_MAX_BIND_MOUNTS 32

/* The relative path from directory from_dir to target, both absolute and
 * canonical (no "." or ".." components, no repeated or trailing slashes).
 * Returns 0, or -1 when out is too small. */
static int compute_relative_path(const char *from_dir, const char *target, char *out, size_t out_size) {
    /* The common prefix ends at the last component boundary both share. */
    size_t common = 0;
    for (size_t i = 0;; i++) {
        char a = from_dir[i], b = target[i];
        bool boundary_a = a == '\0' || a == '/', boundary_b = b == '\0' || b == '/';
        if (boundary_a && boundary_b) {
            common = i;
            if (a == '\0' || b == '\0')
                break;
        } else if (a != b) {
            break;
        }
    }
    out[0] = '\0';
    size_t used = 0;
    /* One ".." for each component of from_dir after the common prefix. */
    for (const char *p = from_dir + common; *p != '\0'; p++) {
        if (*p == '/' || (p > from_dir + common && p[-1] != '/'))
            continue;
        int n = snprintf(out + used, out_size - used, used == 0 ? ".." : "/..");
        if (n < 0 || (size_t) n >= out_size - used)
            return -1;
        used += (size_t) n;
    }
    const char *rest = target + common;
    while (*rest == '/')
        rest++;
    int n = *rest != '\0' ? snprintf(out + used, out_size - used, used == 0 ? "%s" : "/%s", rest) :
            used == 0 ? snprintf(out, out_size, ".") : 0;
    if (n < 0 || (size_t) n >= out_size - used)
        return -1;
    return 0;
}

/* Writes the canonical form of an absolute guest path: repeated slashes,
 * "." components and a trailing slash go; "..", bytes outside ASCII and "/"
 * itself are refused.
 * Returns 0 or _EINVAL. */
static int normalize_bind_path(const char *path, char *out, size_t out_size) {
    if (path[0] != '/')
        return _EINVAL;
    size_t used = 0;
    for (const char *p = path; *p != '\0';) {
        while (*p == '/')
            p++;
        const char *end = p;
        while (*end != '\0' && *end != '/')
            end++;
        size_t length = (size_t) (end - p);
        if (length == 2 && p[0] == '.' && p[1] == '.')
            return _EINVAL;
        /* Mount points are matched byte for byte, while the host may treat
         * differently normalised Unicode spellings as one name; ASCII has
         * one spelling. */
        for (const char *c = p; c < end; c++) {
            if ((unsigned char) *c >= 0x80)
                return _EINVAL;
        }
        if (length > 0 && !(length == 1 && p[0] == '.')) {
            if (used + 1 + length >= out_size)
                return _EINVAL;
            out[used++] = '/';
            memcpy(out + used, p, length);
            used += length;
        }
        p = end;
    }
    out[used] = '\0';
    return used == 0 ? _EINVAL : 0;
}

struct fakefs_bind_mount {
    char path[PATH_MAX];      /* Linux path prefix, e.g. "/var/minis/offloads" */
    char host_path[PATH_MAX]; /* Resolved host path the symlink points to */
    int  path_len;
    int  host_path_len;
    bool active;
    bool read_only;           /* Reject write syscalls with EROFS at fakefs layer. */
    bool for_owner;           /* At a place of the login user's: bind_place_for_owner. */
};

/* The bind table is read by every fakefs operation and changed by
 * fakefs_bind_mount and fakefs_bind_unmount from any thread. g_bind_lock
 * protects it and is the innermost lock: it may be taken while the fakefs
 * database lock, inode locks or other VFS locks are held, and nothing else is
 * acquired while it is held. Readers copy what they need out of the table. */
static host_rwlock_t g_bind_lock = HOST_RWLOCK_INITIALIZER;
/* A writer tries again and again: host_rwlock_t has no queue for writers, and
 * the readers are short. */
static void bind_write_lock(void) {
    while (host_rwlock_trywrlock(&g_bind_lock) != 0) {
        const struct timespec pause = {0, 50000};
        nanosleep(&pause, NULL);
    }
}
/* Serializes fakefs_bind_mount and fakefs_bind_unmount, which change both
 * the table and the root filesystem. Lock order: g_bind_change_lock, then the
 * fakefs database lock, then g_bind_lock. */
static pthread_mutex_t g_bind_change_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fakefs_bind_mount g_bind_mounts[FAKEFS_MAX_BIND_MOUNTS];
struct mount *g_fakefs_mount = NULL;
/* The user mounted folders are for (fakefs_bind_set_owner), root without one.
 * Protected by g_bind_lock. */
static uid_t_ g_bind_owner_uid, g_bind_owner_gid;
/* That user's home folder, or "". Changed and read with g_bind_change_lock. */
static char g_bind_owner_home[PATH_MAX];
/* Active entries of the table, changed with g_bind_lock held for writing.
 * With no folder mounted, the usual case outside the app, the lookups below
 * skip the lock and the walk of the table that every fakefs operation made
 * several times. A lookup that sees 0 while a mount is being added runs as
 * if it had come just before it. */
static atomic_int g_bind_active;

static bool bind_none(void) {
    return atomic_load_explicit(&g_bind_active, memory_order_acquire) == 0;
}

/* Call with g_bind_lock held for writing. */
static void bind_set_active_locked(struct fakefs_bind_mount *entry, bool active) {
    if (entry->active != active)
        atomic_fetch_add_explicit(&g_bind_active, active ? 1 : -1, memory_order_release);
    entry->active = active;
}

/* Table paths always begin with '/'; fakefs paths may not. */
static const char *bind_compare_path(const char *path, char *buf, size_t size) {
    if (path[0] == '/')
        return path;
    snprintf(buf, size, "/%s", path);
    return buf;
}

/* Index of an active mount at or above path, or -1; with read_only, only
 * read-only mounts count. Call with g_bind_lock held. */
static int bind_find_locked(const char *path, bool read_only) {
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active || (read_only && !g_bind_mounts[i].read_only))
            continue;
        int len = g_bind_mounts[i].path_len;
        if (strncmp(g_bind_mounts[i].path, path, len) == 0 && (path[len] == '/' || path[len] == '\0'))
            return i;
    }
    return -1;
}

/* Translate a resolved host path back to a Linux path for bind mounts.
 * e.g. "/Users/.../MinisChat/minis/<sid>/attachments/file.mp4"
 *   -> "/var/minis/attachments/file.mp4"
 * Returns true and writes to out_path if a match was found. */
static bool host_path_within(const char *path, const char *dir) {
    size_t length = strlen(dir);
    return strncmp(path, dir, length) == 0 && (path[length] == '/' || path[length] == '\0');
}

/* What follows the host folder of a mount in a resolved host path, or NULL
 * when the path is elsewhere. F_GETPATH resolves /var -> /private/var on iOS,
 * so the path is also tried without its /private prefix. */
static const char *bind_host_rest(const struct fakefs_bind_mount *entry, const char *resolved) {
    if (host_path_within(resolved, entry->host_path))
        return resolved + entry->host_path_len;
    if (strncmp(entry->host_path, "/var/", 5) == 0 && strncmp(resolved, "/private/var/", 13) == 0 &&
            host_path_within(resolved + 8, entry->host_path))
        return resolved + 8 + entry->host_path_len;
    return NULL;
}

static bool host_path_in_root(const char *resolved) {
    const char *root = g_fakefs_mount != NULL ? g_fakefs_mount->source : NULL;
    return root != NULL && (host_path_within(resolved, root) ||
            (strncmp(resolved, "/private/var/", 13) == 0 && host_path_within(resolved + 8, root)) ||
            (strncmp(root, "/private/var/", 13) == 0 && host_path_within(resolved, root + 8)));
}

bool fakefs_host_path_read_only(const char *resolved) {
    if (bind_none() || host_path_in_root(resolved))
        return false;
    bool found = false;
    host_rwlock_rdlock(&g_bind_lock);
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS && !found; i++)
        found = g_bind_mounts[i].active && g_bind_mounts[i].read_only &&
            bind_host_rest(&g_bind_mounts[i], resolved) != NULL;
    host_rwlock_unlock(&g_bind_lock);
    return found;
}

bool fakefs_bind_mount_resolve_path(const char *resolved, char *out_path, size_t out_size) {
    /* A host path inside the root filesystem's own data directory is a guest
     * path, also when a mounted folder contains that directory: mapping it to
     * the mount would move every guest file under the mount point, with the
     * mount's read-only flag and metadata. */
    if (bind_none() || host_path_in_root(resolved))
        return false;
    /* With nested or repeated host folders, the longest matching host path
     * names the mount the file was reached through. */
    int best = -1, best_len = -1;
    const char *best_rest = NULL;
    host_rwlock_rdlock(&g_bind_lock);
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active)
            continue;
        const char *rest = bind_host_rest(&g_bind_mounts[i], resolved);
        if (rest != NULL && g_bind_mounts[i].host_path_len > best_len) {
            best = i;
            best_len = g_bind_mounts[i].host_path_len;
            best_rest = rest;
        }
    }
    bool fits = false;
    if (best >= 0) {
        int n = snprintf(out_path, out_size, "%s%s", g_bind_mounts[best].path, best_rest);
        fits = n >= 0 && (size_t) n < out_size;
    }
    host_rwlock_unlock(&g_bind_lock);
    return fits;
}

/* Translate a Linux path to a host absolute path if under a bind mount.
 * E.g. "/var/minis/skills/foo" -> "/var/mobile/.../Library/MinisChat/skills/foo"
 * Handles both "/var/minis/..." (with leading /) and "var/minis/..." (without).
 * Returns true and writes to out_path if the path is under a bind mount.
 * A host path that does not fit (host PATH_MAX is shorter than the guest's
 * MAX_PATH) comes back empty, never shortened: callers fail with
 * _ENAMETOOLONG, and an empty path names no file. */
static bool bind_mount_translate_path(const char *path, char *out_path, size_t out_size) {
    if (bind_none())
        return false;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, false);
    if (i >= 0) {
        int n = snprintf(out_path, out_size, "%s%s", g_bind_mounts[i].host_path, cmp_path + g_bind_mounts[i].path_len);
        if (n < 0 || (size_t) n >= out_size)
            out_path[0] = '\0';
    }
    host_rwlock_unlock(&g_bind_lock);
    return i >= 0;
}

bool fakefs_bind_root(const char *path, int *root_fd, char *rest, size_t rest_size) {
    if (bind_none())
        return false;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    char host_root[PATH_MAX];
    bool fits = true;
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, false);
    if (i >= 0) {
        strcpy(host_root, g_bind_mounts[i].host_path);
        const char *tail = cmp_path + g_bind_mounts[i].path_len;
        while (*tail == '/')
            tail++;
        int n = snprintf(rest, rest_size, "%s", tail);
        fits = n >= 0 && (size_t) n < rest_size;
    }
    host_rwlock_unlock(&g_bind_lock);
    if (i < 0)
        return false;
    if (!fits) {
        *root_fd = _ENAMETOOLONG;
        return true;
    }
    /* The folder itself is where the app's grant points: following links in
     * its own path is intended. Nothing below it is followed. */
    int fd = open(host_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && errno == ENOTDIR && rest[0] == '\0') {
        /* A single file mount: the walk starts at the file's folder and the
         * file is the leaf. Its path was made canonical when it was mounted,
         * so the leaf is no link. */
        char *slash = strrchr(host_root, '/');
        if (slash != NULL && slash[1] != '\0' && strlen(slash + 1) < rest_size) {
            strcpy(rest, slash + 1);
            if (slash == host_root)
                slash++;
            *slash = '\0';
            fd = open(host_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        } else {
            errno = ENOTDIR;
        }
    }
    *root_fd = fd < 0 ? errno_map() : fd;
    return true;
}

/* The table slot of the mount a path is under, or -1. */
static int bind_mount_slot(const char *path) {
    if (bind_none())
        return -1;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, false);
    host_rwlock_unlock(&g_bind_lock);
    return i;
}

/* Check if a path is at or under a bind mount prefix. */
static bool is_under_bind_mount(const char *path) {
    if (bind_none())
        return false;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, false);
    host_rwlock_unlock(&g_bind_lock);
    return i >= 0;
}

/* Return true if `path` is at or under a bind mount that was registered
 * with read_only=true. Used by the fakefs write entry points to reject
 * modifications with EROFS. Root bypasses the DAC access_check path, so
 * relying on the meta.db 0555 mode bits alone is insufficient — we enforce
 * it here instead. */
static bool is_under_readonly_bind_mount(const char *path) {
    if (bind_none())
        return false;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, true);
    host_rwlock_unlock(&g_bind_lock);
    return i >= 0;
}

bool fakefs_path_read_only(const char *path) {
    return is_under_readonly_bind_mount(path);
}

/* True when path is a bind mount point or, with ancestors, a directory that
 * contains one. Such paths cannot be renamed or removed (EBUSY): the table is
 * keyed by path and would point at the wrong place. */
static bool is_bind_mount_point(const char *path, bool ancestors) {
    if (bind_none())
        return false;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    size_t len = strlen(cmp_path);
    while (len > 1 && cmp_path[len - 1] == '/')
        len--;
    bool found = false;
    host_rwlock_rdlock(&g_bind_lock);
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS && !found; i++) {
        if (!g_bind_mounts[i].active)
            continue;
        const char *point = g_bind_mounts[i].path;
        if (strncmp(point, cmp_path, len) == 0 && point[len] == '\0')
            found = true;
        else if (ancestors && (len == 1 || (strncmp(point, cmp_path, len) == 0 && point[len] == '/')))
            found = true;
    }
    host_rwlock_unlock(&g_bind_lock);
    return found;
}

/* Auto-create a meta.db entry for a path under a bind mount.
 * Probes the host filesystem to determine if it's a file or directory. */
/* What identifies a host file under a bind mount. birth_ns is 0 where the
 * host filesystem does not report a birth time. */
struct host_identity {
    sqlite3_int64 dev, ino, size, mtime_ns, birth_ns;
    sqlite3_int64 type, ctime_ns; // compared, not stored
};
static void host_identity(const struct stat *host, int fd, const char *host_path, struct host_identity *id);
static void host_identity_add_birth(int fd, const char *host_path, struct host_identity *id);
static void bind_meta_put_locked(struct fakefs_db *fs, inode_t inode, const struct host_identity *id);
static bool bind_host_path(const char *path, const char *host_abs, char *real, size_t size);
static inode_t bind_entry_new_locked(struct fakefs_db *fs, inode_t gone, const char *path, const char *real,
        const struct host_identity *id, const struct stat *host);

/* The guest mode of a host file that has no metadata yet. */
static uint32_t bind_default_mode(const char *path, const struct stat *host_stat) {
    uint32_t mode;
    if (S_ISDIR(host_stat->st_mode))
        mode = S_IFDIR | 0755;
    else if (S_ISLNK(host_stat->st_mode))
        mode = S_IFLNK | 0777;
    else
        mode = S_IFREG | ((host_stat->st_mode & 0111) ? 0755 : 0644);
    /* Files and folders on a read-only mount show no write permission. */
    if (!S_ISLNK(mode) && is_under_readonly_bind_mount(path))
        mode &= ~(uint32_t) 0222;
    return mode;
}

/* The guest owner of a host file that has no metadata yet: the login user
 * under a bind mount at a place of theirs, root anywhere else. */
static void bind_default_owner(const char *path, struct ish_stat *ishstat) {
    ishstat->uid = ishstat->gid = 0;
    if (bind_none())
        return;
    char normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    // The innermost mount decides: one may lie in the folder of another.
    const struct fakefs_bind_mount *inner = NULL;
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        const struct fakefs_bind_mount *entry = &g_bind_mounts[i];
        if (entry->active && host_path_within(cmp_path, entry->path) &&
                (inner == NULL || entry->path_len > inner->path_len))
            inner = entry;
    }
    if (inner != NULL && inner->for_owner) {
        ishstat->uid = g_bind_owner_uid;
        ishstat->gid = g_bind_owner_gid;
    }
    host_rwlock_unlock(&g_bind_lock);
}

/* Whether the host file at path is the one id describes. Guest programs change
 * names with the database locked, so with it locked, as it is here, an entry
 * read for path is that file's own. Without this check a user could swap two
 * names in a mounted folder of theirs at the right moment and have root's file
 * recorded as another, and so given to them as one without metadata. */
static bool bind_host_is(struct mount *mount, const char *path, const struct host_identity *id) {
    struct stat host;
    return realfs_host_lstat(mount, path, &host) == 0 && (sqlite3_int64) host.st_dev == id->dev &&
            (sqlite3_int64) host.st_ino == id->ino && (sqlite3_int64) (host.st_mode & S_IFMT) == id->type;
}

static inode_t bind_mount_ensure_inode(struct fakefs_db *fs, struct mount *mount,
                                       const char *path) {
    db_begin_read(fs);
    inode_t ino = path_get_inode(fs, path);
    db_commit(fs);
    if (ino != 0)
        return ino;

    /* Check if it exists on host — use direct path for bind mounts */
    struct stat host_stat;
    char host_abs[PATH_MAX];
    if (bind_mount_translate_path(path, host_abs, sizeof(host_abs))) {
        if (realfs_host_lstat(mount, path, &host_stat) < 0)
            return 0;
    } else if (realfs_host_lstat(mount, path, &host_stat) < 0) {
        return 0;
    }

    bool recorded = mount == g_fakefs_mount && is_under_bind_mount(path);
    if (!recorded) {
        struct ish_stat ishstat = {.mode = bind_default_mode(path, &host_stat), .uid = 0, .gid = 0, .rdev = 0};
        db_begin_write(fs);
        ino = path_get_inode(fs, path);
        if (ino == 0)
            ino = path_create(fs, path, &ishstat);
        db_commit(fs);
        return ino;
    }
    struct host_identity id;
    host_identity(&host_stat, -1, host_abs, &id);
    host_identity_add_birth(-1, host_abs, &id);
    char real[MAX_PATH];
    bool known = bind_host_path(path, host_abs, real, sizeof(real));
    db_begin_write(fs);
    /* Someone may have moved another file here since, whose entry stays. */
    ino = path_get_inode(fs, path);
    if (ino == 0 && bind_host_is(mount, path, &id))
        ino = bind_entry_new_locked(fs, 0, path, known ? real : NULL, &id, &host_stat);
    db_commit(fs);
    return ino;
}

/* ===== Host identity of entries under bind mounts =====
 * meta.db is keyed by guest path, while other apps rename, delete and
 * recreate files in a mounted folder. bind_meta (fs/fake-migrate.c) records
 * which host file an entry last described: device, inode, birth time, size
 * and mtime. When a lookup finds another host file at the path:
 *   - same device, inode and birth time: the same file; size and mtime are
 *     refreshed (filesystems reuse inode numbers, so a deleted and recreated
 *     file differs by birth time where the host reports one);
 *   - another file but the same size and mtime: the same file recreated by
 *     a file provider whose inode numbers change; the record is refreshed;
 *   - otherwise, an entry recorded for this host file whose own path no
 *     longer exists on the host was renamed by another app: the path takes
 *     over that entry, mode and owner included;
 *   - otherwise the file is new to the guest and gets default metadata.
 * A host file can have more names than one: hard links, and on a volume that
 * takes names without regard to case or Unicode form, every other spelling of
 * a name or of a folder on the way. They share one entry, as the names of one
 * file do on Linux (bind_entry_new_locked).
 * Entries made before bind_meta existed are trusted and recorded. The
 * statements are used only with the database lock held, and only for
 * g_fakefs_mount, the one fakefs with bind mounts. Records confirmed in this
 * session are cached in memory, so an unchanged file costs no query; the
 * cache only ever confirms what equals the host file found now. */
static struct {
    sqlite3 *db;
    bool unavailable;
    sqlite3_stmt *get, *put, *by_host;
} g_bind_meta;

#define BIND_META_CACHE_SIZE 8192
static struct {
    inode_t inode;
    struct host_identity id;
} g_bind_meta_cache[BIND_META_CACHE_SIZE];
/* A leaf lock, like g_bind_lock. */
static pthread_mutex_t g_bind_meta_cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* A hit needs no birth time: any change to a file, recreating it included,
 * changes its ctime, so equal type, device, inode, size, mtime and ctime mean
 * the file confirmed earlier. */
static bool bind_meta_cached(inode_t inode, const struct host_identity *id) {
    pthread_mutex_lock(&g_bind_meta_cache_lock);
    const struct host_identity *cached = &g_bind_meta_cache[inode % BIND_META_CACHE_SIZE].id;
    bool hit = g_bind_meta_cache[inode % BIND_META_CACHE_SIZE].inode == inode && cached->type == id->type &&
            cached->dev == id->dev && cached->ino == id->ino && cached->size == id->size &&
            cached->mtime_ns == id->mtime_ns && cached->ctime_ns == id->ctime_ns;
    pthread_mutex_unlock(&g_bind_meta_cache_lock);
    return hit;
}

static void bind_meta_cache(inode_t inode, const struct host_identity *id) {
    pthread_mutex_lock(&g_bind_meta_cache_lock);
    g_bind_meta_cache[inode % BIND_META_CACHE_SIZE].inode = inode;
    g_bind_meta_cache[inode % BIND_META_CACHE_SIZE].id = *id;
    pthread_mutex_unlock(&g_bind_meta_cache_lock);
}

static void host_identity(const struct stat *host, int fd, const char *host_path, struct host_identity *id) {
    memset(id, 0, sizeof(*id));
    id->type = (sqlite3_int64) (host->st_mode & S_IFMT);
    id->dev = (sqlite3_int64) host->st_dev;
    id->ino = (sqlite3_int64) host->st_ino;
    id->size = (sqlite3_int64) host->st_size;
    id->mtime_ns = (sqlite3_int64) platform_stat_mtime_sec(host) * 1000000000 + platform_stat_mtime_nsec(host);
    id->ctime_ns = (sqlite3_int64) platform_stat_ctime_sec(host) * 1000000000 + platform_stat_ctime_nsec(host);
#if defined(__APPLE__)
    id->birth_ns = (sqlite3_int64) host->st_birthtimespec.tv_sec * 1000000000 + host->st_birthtimespec.tv_nsec;
#endif
    (void) fd;
    (void) host_path;
}

/* Where the birth time costs another system call (Linux), it is read only
 * when the cache cannot confirm the file. */
static void host_identity_add_birth(int fd, const char *host_path, struct host_identity *id) {
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx sx;
    int err = fd >= 0 ? statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, STATX_BTIME, &sx) :
            statx(AT_FDCWD, host_path, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &sx);
    if (err == 0 && (sx.stx_mask & STATX_BTIME))
        id->birth_ns = (sqlite3_int64) sx.stx_btime.tv_sec * 1000000000 + sx.stx_btime.tv_nsec;
#else
    (void) fd;
    (void) host_path;
    (void) id;
#endif
}

/* CONTENT: another host file, of the same size and time. */
enum bind_meta_verdict { BIND_META_SAME, BIND_META_RECORD, BIND_META_CONTENT, BIND_META_OTHER };

static void bind_meta_finalize(void) {
    sqlite3_finalize(g_bind_meta.get);
    sqlite3_finalize(g_bind_meta.put);
    sqlite3_finalize(g_bind_meta.by_host);
    memset(&g_bind_meta, 0, sizeof(g_bind_meta));
    pthread_mutex_lock(&g_bind_meta_cache_lock);
    memset(g_bind_meta_cache, 0, sizeof(g_bind_meta_cache));
    pthread_mutex_unlock(&g_bind_meta_cache_lock);
}

static bool bind_meta_ready_locked(struct fakefs_db *fs) {
    if (g_bind_meta.db == fs->db)
        return !g_bind_meta.unavailable;
    bind_meta_finalize();
    g_bind_meta.db = fs->db;
    /* A database not yet migrated to version 4 simply goes unchecked. */
    g_bind_meta.unavailable =
        sqlite3_prepare_v2(fs->db, "select host_dev, host_ino, size, mtime_ns, birth_ns from bind_meta "
                "where inode = ?", -1, &g_bind_meta.get, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(fs->db, "insert or replace into bind_meta (inode, host_dev, host_ino, size, mtime_ns, "
                "birth_ns) values (?, ?, ?, ?, ?, ?)", -1, &g_bind_meta.put, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(fs->db, "select inode from bind_meta where host_dev = ?1 and host_ino = ?2 and inode != ?3 "
                "and (birth_ns = 0 or ?4 = 0 or birth_ns = ?4)", -1, &g_bind_meta.by_host, NULL) != SQLITE_OK;
    return !g_bind_meta.unavailable;
}

static void bind_meta_put_locked(struct fakefs_db *fs, inode_t inode, const struct host_identity *id) {
    if (!bind_meta_ready_locked(fs))
        return;
    sqlite3_stmt *put = g_bind_meta.put;
    sqlite3_bind_int64(put, 1, (sqlite3_int64) inode);
    sqlite3_bind_int64(put, 2, id->dev);
    sqlite3_bind_int64(put, 3, id->ino);
    sqlite3_bind_int64(put, 4, id->size);
    sqlite3_bind_int64(put, 5, id->mtime_ns);
    sqlite3_bind_int64(put, 6, id->birth_ns);
    if (sqlite3_step(put) == SQLITE_DONE)
        bind_meta_cache(inode, id);
    sqlite3_reset(put);
}

/* Compares the record for inode with the host file now at its path. Call
 * with the database lock held. */
static enum bind_meta_verdict bind_meta_verdict_locked(struct fakefs_db *fs, inode_t inode,
        const struct host_identity *id) {
    if (!bind_meta_ready_locked(fs))
        return BIND_META_SAME;
    db_ensure_txn(fs);
    sqlite3_stmt *get = g_bind_meta.get;
    sqlite3_bind_int64(get, 1, (sqlite3_int64) inode);
    enum bind_meta_verdict verdict = BIND_META_RECORD;
    if (sqlite3_step(get) == SQLITE_ROW) {
        sqlite3_int64 birth = sqlite3_column_int64(get, 4);
        bool same_file = sqlite3_column_int64(get, 0) == id->dev && sqlite3_column_int64(get, 1) == id->ino &&
                (birth == 0 || id->birth_ns == 0 || birth == id->birth_ns);
        // FAT numbers a file by its first block: an empty one has the number
        // of all empty ones, and another one once something is written.
        if (!same_file && (sqlite3_column_int64(get, 2) == 0 || id->size == 0) &&
                sqlite3_column_int64(get, 0) == id->dev && birth == id->birth_ns)
            same_file = true;
        bool same_content = sqlite3_column_int64(get, 2) == id->size && sqlite3_column_int64(get, 3) == id->mtime_ns;
        if (same_file)
            verdict = same_content && birth == id->birth_ns && sqlite3_column_int64(get, 1) == id->ino ? BIND_META_SAME : BIND_META_RECORD;
        else
            verdict = same_content ? BIND_META_CONTENT : BIND_META_OTHER;
    }
    sqlite3_reset(get);
    if (verdict == BIND_META_SAME)
        bind_meta_cache(inode, id);
    return verdict;
}

/* The same as bind_host_path by reading the folders on the way, for a host
 * that tells no full path (some file providers). A name that is there as it is
 * asked for is the host's own; otherwise it is the entry of the same file. */
static bool bind_host_listed(const char *path, char *real, size_t size) {
    char asked[MAX_PATH], normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    host_rwlock_rdlock(&g_bind_lock);
    int i = bind_find_locked(cmp_path, false);
    size_t len = i >= 0 ? (size_t) g_bind_mounts[i].path_len : 0;
    host_rwlock_unlock(&g_bind_lock);
    if (i < 0 || strlen(cmp_path) >= sizeof(asked) || len >= size)
        return false;
    memcpy(real, cmp_path, len);
    real[len] = '\0';
    size_t used = len;
    for (const char *name = cmp_path + len; *name == '/';) {
        name++;
        const char *end = name + strcspn(name, "/");
        size_t name_len = (size_t) (end - name);
        memcpy(asked, cmp_path, end - cmp_path);
        asked[end - cmp_path] = '\0';
        const char *last = asked + (name - cmp_path);
        struct stat host;
        int fd = realfs_host_lstat(g_fakefs_mount, asked, &host) < 0 ? -1 :
            realfs_host_openat(g_fakefs_mount, real, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        DIR *dir = fd < 0 ? NULL : fdopendir(fd);
        if (dir == NULL) {
            if (fd >= 0)
                close(fd);
            return false;
        }
        char spelled[MAX_NAME * 4 + 1] = "";
        for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
            if (strcmp(entry->d_name, last) == 0) {
                strlcpy(spelled, entry->d_name, sizeof(spelled));
                break;
            }
            if (entry->d_ino == host.st_ino || (spelled[0] == '\0' && strcasecmp(entry->d_name, last) == 0))
                strlcpy(spelled, entry->d_name, sizeof(spelled));
        }
        closedir(dir);
        size_t spelled_len = strlen(spelled);
        if (name_len == 0 || spelled_len == 0 || used + 1 + spelled_len >= size)
            return false;
        real[used] = '/';
        memcpy(real + used + 1, spelled, spelled_len + 1);
        used += 1 + spelled_len;
        name = end;
    }
    return true;
}

/* The guest path of a host file as the host itself spells it, every folder
 * included, or false when the host does not tell. */
static bool bind_host_path(const char *path, const char *host_abs, char *real, size_t size) {
    char found[MAX_PATH], normalized[MAX_PATH];
    const char *cmp_path = bind_compare_path(path, normalized, sizeof(normalized));
    // Two ways to ask: a link or a socket cannot be opened for the first.
    for (int way = 0; way < 2; way++) {
#ifdef __APPLE__
        if (way == 0) {
            int fd = open(host_abs, O_EVTONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            int err = fd < 0 ? -1 : platform_fd_get_path(fd, found, sizeof(found));
            if (fd >= 0)
                close(fd);
            if (err < 0)
                continue;
        } else {
            struct attrlist wanted = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FULLPATH};
            struct {
                u_int32_t length;
                attrreference_t path;
                char room[MAX_PATH];
            } __attribute__((aligned(4), packed)) attrs;
            if (getattrlist(host_abs, &wanted, &attrs, sizeof(attrs), FSOPT_NOFOLLOW) < 0 ||
                    attrs.length > sizeof(attrs))
                continue;
            strlcpy(found, (const char *) &attrs.path + attrs.path.attr_dataoffset, sizeof(found));
        }
#else
        int fd = way == 0 ? open(host_abs, O_PATH | O_NOFOLLOW | O_CLOEXEC) : -1;
        int err = fd < 0 ? -1 : platform_fd_get_path(fd, found, sizeof(found));
        if (fd >= 0)
            close(fd);
        if (err < 0)
            continue;
#endif
        bool told = false;
        host_rwlock_rdlock(&g_bind_lock);
        int i = bind_find_locked(cmp_path, false);
        const char *rest = i >= 0 ? bind_host_rest(&g_bind_mounts[i], found) : NULL;
        if (rest != NULL)
            told = (size_t) snprintf(real, size, "%s%s", g_bind_mounts[i].path, rest) < size;
        host_rwlock_unlock(&g_bind_lock);
        if (told)
            return true;
    }
    return bind_host_listed(path, real, size);
}

/* Copies up to max paths of inode, all of them if there are fewer. */
static int inode_paths_locked(struct fakefs_db *fs, inode_t inode, char (*paths)[MAX_PATH], int max, int skip) {
    db_ensure_txn(fs);
    sqlite3_stmt *stmt = fs->stmt.path_from_inode;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64) inode);
    int count = 0;
    while (count < max && sqlite3_step(stmt) == SQLITE_ROW) {
        const char *found = (const char *) sqlite3_column_text(stmt, 0);
        if (skip-- > 0 || found == NULL || strlen(found) >= MAX_PATH)
            continue;
        strcpy(paths[count++], found);
    }
    sqlite3_reset(stmt);
    return count;
}

/* Whether no other name of inode leads to another file than id's: only then
 * can a file of the same size and time be taken for the entry's own. */
static bool bind_names_agree_locked(struct fakefs_db *fs, inode_t inode, const char *path,
        const struct host_identity *id) {
    char name[1][MAX_PATH];
    struct stat st;
    for (int i = 0; inode_paths_locked(fs, inode, name, 1, i) == 1; i++) {
        if (strcmp(name[0], path) != 0 && realfs_host_lstat(g_fakefs_mount, name[0], &st) != _ENOENT &&
                !bind_host_is(g_fakefs_mount, name[0], id))
            return false;
    }
    return true;
}

/* Moves the entries of what is in the folder from, a spelling that leads to
 * it no more, to the folder's new name. What has an entry there keeps that. */
static void bind_names_move_locked(struct fakefs_db *fs, const char *from, const char *to) {
    static const char *const changes[] = {
        "update or ignore paths set path = cast(?3 || substr(path, ?4) as blob) where path > ?1 and path < ?2",
        "delete from paths where path > ?1 and path < ?2",
    };
    char first[MAX_PATH + 1], last[MAX_PATH + 1];
    int len = snprintf(first, sizeof(first), "%s/", from);
    snprintf(last, sizeof(last), "%s0", from); // '0' follows '/'
    db_ensure_txn(fs);
    for (int i = 0; i < 2; i++) {
        sqlite3_stmt *change = NULL;
        if (sqlite3_prepare_v2(fs->db, changes[i], -1, &change, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(change, 1, first, len, SQLITE_TRANSIENT);
            sqlite3_bind_blob(change, 2, last, len, SQLITE_TRANSIENT);
            if (i == 0) {
                sqlite3_bind_blob(change, 3, to, (int) strlen(to), SQLITE_TRANSIENT);
                sqlite3_bind_int(change, 4, len);
            }
            sqlite3_step(change);
        }
        sqlite3_finalize(change);
    }
    fake_db_cache_forget_paths(fs);
}

/* After a name of inode is gone or leads to another file: so do its other
 * spellings, whose entries go too. id is the host file of inode, and to its
 * new name if it was renamed. A name the host cannot look at now stays. */
static void bind_names_drop_locked(struct fakefs_db *fs, inode_t inode, const struct host_identity *id,
        const char *to) {
    char name[1][MAX_PATH];
    for (int i = 0; inode != 0 && inode_paths_locked(fs, inode, name, 1, i) == 1;) {
        struct stat host;
        int err = is_under_bind_mount(name[0]) ? realfs_host_lstat(g_fakefs_mount, name[0], &host) : _EIO;
        if (err == _ENOENT || err == _ENOTDIR || (err == 0 && !bind_host_is(g_fakefs_mount, name[0], id))) {
            path_unlink(fs, name[0]);
            if (to != NULL && id->type == S_IFDIR && strcmp(name[0], to) != 0)
                bind_names_move_locked(fs, name[0], to);
        } else {
            i++;
        }
    }
}

/* The file at path before a change of its name, for bind_names_drop_locked.
 * False outside bind mounts, when there is none, and when the entry of path
 * is still that of another file, whose other names have to stay. */
static bool bind_names_begin(struct mount *mount, const char *path, struct host_identity *id) {
    struct stat host;
    if (mount != g_fakefs_mount || !is_under_bind_mount(path) || realfs_host_lstat(mount, path, &host) < 0)
        return false;
    host_identity(&host, -1, NULL, id);
    inode_t inode = path_get_inode(&mount->fakefs, path);
    return inode != 0 && bind_meta_verdict_locked(&mount->fakefs, inode, id) <= BIND_META_RECORD;
}

/* Records the host file just made at path for its new entry, so that its
 * other names find the entry. */
static void bind_meta_made_locked(struct mount *mount, const char *path, inode_t inode) {
    struct stat host;
    char host_abs[PATH_MAX];
    if (mount != g_fakefs_mount || !bind_mount_translate_path(path, host_abs, sizeof(host_abs)) ||
            realfs_host_lstat(mount, path, &host) < 0)
        return;
    struct host_identity id;
    host_identity(&host, -1, host_abs, &id);
    host_identity_add_birth(-1, host_abs, &id);
    bind_meta_put_locked(&mount->fakefs, inode, &id);
}

/* The entry recorded for the host file id describes, other than inode's, with
 * one of its paths in found. ELSEWHERE: a path in another mount. GONE: the
 * host has nothing there any more. LIVE: the path leads to the file. The last
 * of these that is found counts. real is the host's spelling of path if the
 * file has one name: then an empty file is the same only if the other path is
 * spelled so too, because on FAT all empty files have one number. */
enum bind_match { BIND_NO_MATCH, BIND_ELSEWHERE, BIND_GONE, BIND_LIVE };
static enum bind_match bind_meta_find_locked(struct fakefs_db *fs, inode_t inode, const char *path,
        const struct host_identity *id, const char *real, bool one_name, inode_t *match, char *found) {
    if (!bind_meta_ready_locked(fs))
        return BIND_NO_MATCH;
    db_ensure_txn(fs);
    int slot = bind_mount_slot(path);
    enum bind_match result = BIND_NO_MATCH;
    sqlite3_stmt *by_host = g_bind_meta.by_host;
    sqlite3_bind_int64(by_host, 1, id->dev);
    sqlite3_bind_int64(by_host, 2, id->ino);
    sqlite3_bind_int64(by_host, 3, (sqlite3_int64) inode);
    sqlite3_bind_int64(by_host, 4, id->birth_ns);
    while (result != BIND_LIVE && sqlite3_step(by_host) == SQLITE_ROW) {
        inode_t candidate = (inode_t) sqlite3_column_int64(by_host, 0);
        char name[1][MAX_PATH];
        for (int i = 0; result != BIND_LIVE && inode_paths_locked(fs, candidate, name, 1, i) == 1; i++) {
            struct stat st;
            int candidate_slot = bind_mount_slot(name[0]);
            if (candidate_slot < 0 || strcmp(name[0], path) == 0)
                continue;
            enum bind_match kind = BIND_NO_MATCH;
            if (realfs_host_lstat(g_fakefs_mount, name[0], &st) == _ENOENT)
                kind = candidate_slot == slot ? BIND_GONE : BIND_ELSEWHERE;
            else if (bind_host_is(g_fakefs_mount, name[0], id))
                kind = candidate_slot == slot ? BIND_LIVE : BIND_ELSEWHERE;
            if (kind <= result)
                continue;
            char spelled[MAX_PATH], host_abs[PATH_MAX];
            if (kind == BIND_LIVE && one_name && id->size == 0 && id->type == S_IFREG &&
                    (real == NULL || !bind_mount_translate_path(name[0], host_abs, sizeof(host_abs)) ||
                    !bind_host_path(name[0], host_abs, spelled, sizeof(spelled)) || strcmp(spelled, real) != 0))
                continue;
            result = kind;
            *match = candidate;
            strcpy(found, name[0]);
        }
    }
    sqlite3_reset(by_host);
    return result;
}

/* Entries under bind mounts whose record is missing, or was made when the
 * volume had another device number, are recorded as their files are now.
 * Needed only for a file with several names, and once for each set of mounts:
 * new entries are recorded as they are made. */
static bool g_bind_all_recorded; // in the database's section
static void bind_meta_record_all_locked(struct fakefs_db *fs) {
    if (g_bind_all_recorded || !bind_meta_ready_locked(fs))
        return;
    g_bind_all_recorded = true;
    db_ensure_txn(fs);
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        char from[PATH_MAX + 1], to[PATH_MAX + 1];
        host_rwlock_rdlock(&g_bind_lock);
        bool active = g_bind_mounts[i].active;
        snprintf(from, sizeof(from), "%s/", g_bind_mounts[i].path);
        snprintf(to, sizeof(to), "%s0", g_bind_mounts[i].path); // '0' follows '/'
        host_rwlock_unlock(&g_bind_lock);
        if (!active)
            continue;
        sqlite3_stmt *rows = NULL;
        if (sqlite3_prepare_v2(fs->db, "select paths.path, paths.inode, b.host_dev, b.host_ino, b.birth_ns from paths "
                "left join bind_meta b on b.inode = paths.inode where paths.path > ?1 and paths.path < ?2 "
                "order by paths.path", -1, &rows, NULL) != SQLITE_OK) {
            sqlite3_finalize(rows);
            continue;
        }
        sqlite3_bind_blob(rows, 1, from, (int) strlen(from), SQLITE_TRANSIENT);
        sqlite3_bind_blob(rows, 2, to, (int) strlen(to), SQLITE_TRANSIENT);
        // Only records are written meanwhile, and only those of rows read.
        while (sqlite3_step(rows) == SQLITE_ROW) {
            const char *name = (const char *) sqlite3_column_text(rows, 0);
            struct stat host;
            if (name == NULL || strlen(name) >= MAX_PATH)
                continue;
            bool recorded = sqlite3_column_type(rows, 2) != SQLITE_NULL;
            if (realfs_host_lstat(g_fakefs_mount, name, &host) < 0 || S_ISDIR(host.st_mode))
                continue;
            struct host_identity id;
            host_identity(&host, -1, NULL, &id);
            if (recorded && (sqlite3_column_int64(rows, 2) == id.dev || sqlite3_column_int64(rows, 3) != id.ino))
                continue;
            char host_abs[PATH_MAX];
            if (bind_mount_translate_path(name, host_abs, sizeof(host_abs)))
                host_identity_add_birth(-1, host_abs, &id);
            sqlite3_int64 birth = sqlite3_column_int64(rows, 4);
            if (!recorded || birth == 0 || id.birth_ns == 0 || birth == id.birth_ns)
                bind_meta_put_locked(fs, (inode_t) sqlite3_column_int64(rows, 1), &id);
        }
        sqlite3_finalize(rows);
    }
}

/* Makes the entry of the host file at path, which has none. real is the path
 * as the host spells it, NULL if unknown; gone is an entry path had, which is
 * not this file's. A file that has an entry by another name shares it, so that
 * a chmod or chown by any name holds for all; one another app renamed takes
 * its entry along. Only a file certain to be new to the guest gets the login
 * user as owner. In a database transaction that writes. */
static inode_t bind_entry_new_locked(struct fakefs_db *fs, inode_t gone, const char *path, const char *real,
        const struct host_identity *id, const struct stat *host) {
    char other[MAX_PATH];
    inode_t inode = 0;
    enum bind_match match = bind_meta_find_locked(fs, gone, path, id, real, host->st_nlink == 1, &inode, other);
    if (match == BIND_NO_MATCH && !S_ISDIR(host->st_mode) && host->st_nlink > 1) {
        bind_meta_record_all_locked(fs);
        match = bind_meta_find_locked(fs, gone, path, id, real, host->st_nlink == 1, &inode, other);
    }
    if (match != BIND_LIVE && real != NULL && strcmp(real, path) != 0 && bind_host_is(g_fakefs_mount, real, id)) {
        // Another spelling: the entry is that of the host's own.
        inode = path_get_inode(fs, real);
        if (inode != 0) {
            enum bind_meta_verdict verdict = bind_meta_verdict_locked(fs, inode, id);
            if (verdict == BIND_META_OTHER ||
                    (verdict == BIND_META_CONTENT && !bind_names_agree_locked(fs, inode, real, id))) {
                path_unlink(fs, real);
                inode = 0;
            }
        }
        if (inode == 0)
            inode = bind_entry_new_locked(fs, gone, real, real, id, host);
        match = BIND_LIVE;
        strcpy(other, real);
    }
    if (match == BIND_LIVE || match == BIND_GONE) {
        path_link(fs, other, path);
        if (match == BIND_GONE)
            path_unlink(fs, other);
    } else {
        struct ish_stat fresh = {.mode = bind_default_mode(path, host)}, shared;
        if (real != NULL)
            bind_default_owner(path, &fresh);
        else if (!S_ISLNK(fresh.mode))
            fresh.mode &= ~(uint32_t) 0077; // it may be anyone's
        // The folder is mounted twice, or the file has come from another
        // mount. Each mount keeps entries of its own, and this one starts as
        // the other is, but root's where all is root's.
        if (match == BIND_ELSEWHERE && inode_read_stat_if_exist(fs, inode, &shared) &&
                (shared.mode & S_IFMT) == (fresh.mode & S_IFMT)) {
            if (fresh.uid == 0 && shared.uid != 0) {
                fresh.mode &= S_IFMT | (shared.mode & 0777);
            } else {
                fresh.uid = shared.uid;
                fresh.gid = shared.gid;
                fresh.mode = is_under_readonly_bind_mount(path) ? shared.mode & ~(uint32_t) 0222 : shared.mode;
            }
        }
        inode = path_create(fs, path, &fresh);
    }
    if (inode != 0)
        bind_meta_put_locked(fs, inode, id);
    return inode;
}

/* Checks the entry for a path under a bind mount against the host file now
 * there (id) and corrects it as described above. *inode and, if given,
 * *ishstat are updated to what the guest should see. */
static void bind_meta_reconcile(struct mount *mount, const char *path, inode_t *inode, struct ish_stat *ishstat,
        struct host_identity *id, int fd, const char *host_path) {
    struct fakefs_db *fs = &mount->fakefs;
    if (mount != g_fakefs_mount || *inode == 0)
        return;
    /* The host has another kind of file at the path, such as a folder where
     * the entry describes a file; whatever is recorded, it is not the same
     * file. Links made in the guest are regular files on the host. */
    bool type_changed = ishstat != NULL && (sqlite3_int64) (ishstat->mode & S_IFMT) != id->type &&
            !(S_ISLNK(ishstat->mode) && id->type == S_IFREG);
    if (!type_changed && bind_meta_cached(*inode, id))
        return;
    host_identity_add_birth(fd, host_path, id);
    db_begin_read(fs);
    enum bind_meta_verdict verdict = type_changed ? BIND_META_OTHER : bind_meta_verdict_locked(fs, *inode, id);
    db_commit(fs);
    if (verdict == BIND_META_SAME)
        return;

    inode_t old_inode = *inode, new_inode = *inode;
    db_begin_write(fs);
    if (path_get_inode(fs, path) != old_inode || !bind_host_is(mount, path, id)) {
        db_commit(fs);
        return;
    }
    /* Decide again: another thread may have corrected the entry. */
    if (!type_changed)
        verdict = bind_meta_verdict_locked(fs, *inode, id);
    if (verdict == BIND_META_CONTENT)
        verdict = bind_names_agree_locked(fs, old_inode, path, id) ? BIND_META_RECORD : BIND_META_OTHER;
    struct stat host;
    if (verdict == BIND_META_OTHER && realfs_host_lstat(mount, path, &host) == 0) {
        char real[MAX_PATH], host_abs[PATH_MAX];
        bool known = bind_mount_translate_path(path, host_abs, sizeof(host_abs)) &&
            bind_host_path(path, host_abs, real, sizeof(real));
        path_unlink(fs, path);
        new_inode = bind_entry_new_locked(fs, old_inode, path, known ? real : NULL, id, &host);
    } else if (verdict == BIND_META_RECORD) {
        bind_meta_put_locked(fs, old_inode, id);
    }
    if (ishstat != NULL && new_inode != old_inode)
        inode_read_stat_if_exist(fs, new_inode, ishstat);
    db_commit(fs);
    if (new_inode != old_inode) {
        *inode = new_inode;
        inode_check_orphaned(mount, old_inode);
    }
}

/* Host symbolic links inside a bind mount are guest symbolic links: the guest
 * reads their target and resolves it in the guest's own namespace, so a link
 * cannot lead outside the guest to an arbitrary host path, and host opens
 * below never follow a link at the last component. When the host has a link
 * where meta.db records something else (an entry made before links were
 * recognised, or a file another app replaced with a link), the entry is
 * corrected here. Returns true when path is a host link. */
static bool bind_mount_note_symlink(struct fakefs_db *fs, const char *path) {
    char host_abs[PATH_MAX];
    struct stat host_stat;
    if (!bind_mount_translate_path(path, host_abs, sizeof(host_abs)) || g_fakefs_mount == NULL ||
            realfs_host_lstat(g_fakefs_mount, path, &host_stat) < 0 || !S_ISLNK(host_stat.st_mode))
        return false;
    struct ish_stat ishstat;
    ino_t inode;
    db_begin_write(fs);
    // Again, now that no guest program can move another file here.
    if (realfs_host_lstat(g_fakefs_mount, path, &host_stat) < 0 || !S_ISLNK(host_stat.st_mode)) {
        db_commit(fs);
        return false;
    }
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_commit(fs);
        return bind_mount_ensure_inode(fs, g_fakefs_mount, path) != 0;
    }
    if (!S_ISLNK(ishstat.mode)) {
        ishstat.mode = S_IFLNK | 0777;
        inode_write_stat(fs, inode, &ishstat);
    }
    db_commit(fs);
    return true;
}

// this exists only to override readdir to fix the returned inode numbers
static struct fd_ops fakefs_fdops;

// The owner and group of a new file at path, by its directory. In a database
// transaction.
static void new_owner(struct fakefs_db *fs, const char *path, struct ish_stat *ishstat) {
    char dir_path[MAX_PATH];
    const char *slash = strrchr(path, '/');
    size_t len = slash != NULL ? slash - path : 0;
    memcpy(dir_path, path, len);
    dir_path[len] = '\0';
    struct ish_stat dir;
    ino_t dir_inode;
    ishstat->uid = current->fsuid;
    if (path_read_stat(fs, dir_path, &dir, &dir_inode)) {
        mode_t_ mode = ishstat->mode;
        ishstat->gid = new_file_gid(dir.mode, dir.gid, &mode);
        ishstat->mode = mode;
    } else {
        ishstat->gid = current->fsgid;
    }
}

// What is at path. In a mounted folder other apps make and remove files too:
// the host tells whether there is one. One without an entry came after the
// path was looked up, and counts as root's.
static bool name_read_stat(struct fakefs_db *fs, const char *path, struct ish_stat *ishstat) {
    ino_t inode;
    if (g_fakefs_mount == NULL || fs != &g_fakefs_mount->fakefs || !is_under_bind_mount(path))
        return path_read_stat(fs, path, ishstat, &inode);
    struct stat host;
    if (realfs_host_lstat(g_fakefs_mount, path, &host) < 0)
        return false;
    if (!path_read_stat(fs, path, ishstat, &inode)) {
        *ishstat = (struct ish_stat) {.mode = bind_default_mode(path, &host)};
    }
    return true;
}

// Whether the caller may make or remove the name path, as path_normalize has
// checked already: again in the section that does it, as someone else may
// have put another file or folder there since. In a sticky directory (/tmp)
// that file may be root's. Leaves a name that is there already, or not there
// to remove, to the call itself, which has its own error for it.
static int name_change_check(struct fakefs_db *fs, const char *path, bool makes, bool removes) {
    // Before the host's file is made, and not for a rename, which needs little.
    if (makes && !removes && !fake_db_has_room(fs) && path_get_inode(fs, path) == 0)
        return _ENOSPC;
    if (current == NULL || fs_superuser())
        return 0;
    struct ish_stat entry, dir;
    bool exists = name_read_stat(fs, path, &entry);
    if (exists ? !removes : !makes)
        return 0;
    char dir_path[MAX_PATH];
    const char *slash = strrchr(path, '/');
    size_t len = slash != NULL ? slash - path : 0;
    memcpy(dir_path, path, len);
    dir_path[len] = '\0';
    if (!name_read_stat(fs, dir_path, &dir))
        return _ENOENT;
    struct statbuf stat = {.mode = dir.mode, .uid = dir.uid, .gid = dir.gid};
    int err = access_check(&stat, AC_W | AC_X);
    if (err == 0 && exists && (dir.mode & S_ISVTX) && current->fsuid != entry.uid && current->fsuid != dir.uid)
        err = _EPERM;
    return err;
}

// Whether path still names the host's file that was opened. Every guest
// change of a name is made with the database locked, as it is here, so the
// entry read with it is then that file's and not another's.
static bool opened_is_at(struct mount *mount, const char *path, struct fd *fd) {
    struct stat opened, named;
    if (fstat(fd->real_fd, &opened) < 0)
        return false;
    // The host takes a path of up to PATH_MAX bytes at once, which are 1024 on
    // Darwin and 4096 on Linux. A longer one goes the slower way, in pieces.
    // The path of a mounted folder is walked without following host links.
    int err = strlen(path) < PATH_MAX && !is_under_bind_mount(path) ? fstatat(mount->root_fd, fix_path(path), &named, AT_SYMLINK_NOFOLLOW) :
        realfs_host_lstat(mount, path, &named);
    return err == 0 &&
        opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

// Makes the descriptor of a file whose host file is open: NULL if someone has
// deleted the file since its entry was read.
static struct fd *fakefs_opened(struct mount *mount, struct fd *fd) {
    struct fakefs_db *fs = &mount->fakefs;
    // Retain the inode before generic_openat's fstat, keeping its expensive
    // metadata read outside the global inode lock (OpenMinis a1e8b1e2).
    fd->inode = inode_get(mount, fd->fake_inode);
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    // It keeps its entry from here on. Before, someone may have deleted it.
    struct ish_stat kept;
    db_begin_read(fs);
    fs->opened++; // after inode_get: see struct removal
    bool there = inode_read_stat_if_exist(fs, fd->fake_inode, &kept);
    db_commit(fs);
    if (!there) {
        fd_close(fd);
        return NULL;
    }
    fd->ops = &fakefs_fdops;
    return fd;
}

// Opens what is there already, outside the shared folders: the host's file is
// opened with the database locked, as every guest change of a name is made,
// so it is the one the entry describes. Not a FIFO, whose open waits in the
// host for the other end. NULL when it has to be done the other way.
static struct fd *fakefs_open_locked(struct mount *mount, const char *path, int flags) {
    struct fakefs_db *fs = &mount->fakefs;
    struct ish_stat ishstat;
    inode_t inode;
    db_begin_read(fs);
    bool there = path_read_stat(fs, path, &ishstat, &inode);
    struct fd *fd = NULL;
    if (there && S_ISDIR(ishstat.mode) && (flags & O_CREAT_))
        fd = ERR_PTR(_EISDIR); // as the host answers to the flag
    else if (there && !S_ISFIFO(ishstat.mode))
        // Without the two flags that realfs_open asks the host for more with, in
        // case it is a FIFO.
        fd = realfs.open(mount, path, flags & ~(O_CREAT_ | O_DIRECTORY_ | O_PATH_), 0);
    db_commit(fs);
    // An entry without its host file: O_CREAT makes the file.
    if (IS_ERR(fd) && PTR_ERR(fd) == _ENOENT && (flags & O_CREAT_))
        return NULL;
    if (fd != NULL && !IS_ERR(fd))
        fd->fake_inode = inode;
    return fd;
}

// Apple's file system takes the Unicode normal forms of a name for one name, so
// what it finds under path may be the file of another guest name. Whether the
// host file fd is open on is called something else than path says.
static bool host_name_differs(int fd, const char *path) {
#ifdef __APPLE__
    struct attrlist wanted = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_NAME};
    struct {
        u_int32_t length;
        attrreference_t name;
        char room[MAX_NAME * 3 + 4];
    } __attribute__((aligned(4), packed)) found;
    if (fgetattrlist(fd, &wanted, &found, sizeof(found), 0) < 0)
        return false;
    const char *name = (const char *) &found.name + found.name.attr_dataoffset;
    const char *slash = strrchr(path, '/');
    return strcmp(name, slash != NULL ? slash + 1 : path) != 0;
#else
    (void) fd;
    (void) path;
    return false;
#endif
}

// Whether the host has the file of another guest name under path, which has no
// entry of its own. One that is src's own, to be renamed, is not another.
static bool host_has_other(struct mount *mount, const char *src, const char *path) {
#ifdef __APPLE__
    int fd = realfs_host_openat(mount, path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW, 0);
    if (fd < 0)
        return false;
    struct stat found, moved;
    bool other = host_name_differs(fd, path) && !(fstat(fd, &found) == 0 &&
            realfs_host_lstat(mount, src, &moved) == 0 && found.st_dev == moved.st_dev && found.st_ino == moved.st_ino);
    close(fd);
    return other;
#else
    (void) mount;
    (void) src;
    (void) path;
    return false;
#endif
}

// NULL if the file was replaced or removed during the open.
static struct fd *fakefs_open_once(struct mount *mount, const char *path, int flags, int mode) {
    struct fakefs_db *fs = &mount->fakefs;

    /* Reject any write-intent open under a read-only bind mount.
     * iSH processes run as root and bypass the meta.db mode DAC check,
     * so the 0555 bits on the mount dir don't actually block anything. */
    if ((flags & (O_WRONLY_ | O_RDWR_ | O_CREAT_ | O_TRUNC_ | O_APPEND_)) &&
        is_under_readonly_bind_mount(path)) {
        return ERR_PTR(_EROFS);
    }

    if (!((flags & O_CREAT_) && (flags & O_EXCL_)) && !is_under_bind_mount(path)) {
        struct fd *opened = fakefs_open_locked(mount, path, flags);
        if (opened != NULL)
            return IS_ERR(opened) ? opened : fakefs_opened(mount, opened);
    }

    /* For bind-mounted paths, open below the mount's host folder, one
     * component at a time without following host links (realfs_host_openat):
     * a host link in the folder never leads the open out of it. */
    char host_abs[PATH_MAX];
    struct fd *fd;
    // A new file has its owner and mode from the first moment anyone else can
    // find it: the host's file and the entry are made as one step, as in
    // mkdir and mknod. This open never waits, as it opens nothing that is
    // there already.
    bool creates = (flags & O_CREAT_) && (flags & O_EXCL_);
    if (creates) {
        db_begin_write(fs);
        int err = name_change_check(fs, path, true, false);
        if (err < 0) {
            db_rollback(fs);
            return ERR_PTR(err);
        }
    }
    if (bind_mount_translate_path(path, host_abs, sizeof(host_abs))) {
        if (host_abs[0] == '\0') {
            if (creates)
                db_rollback(fs);
            return ERR_PTR(_ENAMETOOLONG);
        }
        int real_flags = 0;
        if (flags & O_RDONLY_) real_flags |= O_RDONLY;
        if (flags & O_WRONLY_) real_flags |= O_WRONLY;
        if (flags & O_RDWR_) real_flags |= O_RDWR;
        // Only an open that has checked the folder makes a file.
        if (creates) real_flags |= O_CREAT | O_EXCL;
        if (flags & O_TRUNC_) real_flags |= O_TRUNC;
        if (flags & O_APPEND_) real_flags |= O_APPEND;
        if (flags & O_NONBLOCK_) real_flags |= O_NONBLOCK;
        // As in realfs_open: these opens must not wait for a FIFO's writer.
        bool no_wait = (flags & (O_DIRECTORY_ | O_PATH_)) && !(flags & O_NONBLOCK_);
        if (no_wait)
            real_flags |= O_NONBLOCK;
        /* The guest has resolved its links already; a host link here is
         * one meta.db does not know about, and must not be followed. */
        real_flags |= O_NOFOLLOW;
        // Reserve the descriptor before a create/truncate can have effects.
        fd = fd_create(&realfs_fdops);
        if (fd == NULL) {
            if (creates)
                db_rollback(fs);
            return ERR_PTR(_ENOMEM);
        }
        int fd_no = realfs_host_openat(mount, path, real_flags, 0666);
        if (fd_no < 0) {
            if (creates)
                db_rollback(fs);
            free(fd);
            return ERR_PTR(fd_no);
        }
        if (no_wait)
            realfs_clear_nonblock(fd_no);
        fd->real_fd = fd_no;
        fd->dir = NULL;
    } else {
        fd = realfs.open(mount, path, flags, 0666);
        if (IS_ERR(fd)) {
            if (creates)
                db_rollback(fs);
            return fd;
        }
    }
    // Plain opens only read metadata; avoid acquiring SQLite's writer lock.
    if (!(flags & O_CREAT_))
        db_begin_read(fs);
    else if (!creates)
        db_begin_write(fs);
    if (!creates && !opened_is_at(mount, path, fd)) {
        db_rollback(fs);
        fd_close(fd);
        return NULL;
    }
    // The host had no such file: an entry left behind is not this one's.
    fd->fake_inode = creates ? 0 : path_get_inode(fs, path);
    if (flags & O_CREAT_) {
        struct ish_stat ishstat;
        ishstat.mode = mode | S_IFREG;
        ishstat.rdev = 0;
        // Two names must not share one file.
        if (fd->fake_inode == 0 && !creates && !is_under_bind_mount(path) && host_name_differs(fd->real_fd, path)) {
            db_rollback(fs);
            fd_close(fd);
            return ERR_PTR(_EEXIST);
        }
        // Another app's file is not this program's for having opened it.
        if (fd->fake_inode == 0 && (creates || !is_under_bind_mount(path))) {
            new_owner(fs, path, &ishstat);
            fd->fake_inode = path_create(fs, path, &ishstat);
            bind_meta_made_locked(mount, path, fd->fake_inode);
        }
    }
    int err = db_commit(fs);
    if (err < 0) {
        if (creates)
            realfs.unlink(mount, path);
        fd_close(fd);
        return ERR_PTR(err);
    }
    if (fd->fake_inode == 0) {
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            fd->fake_inode = bind_mount_ensure_inode(fs, mount, path);
        }
        if (fd->fake_inode == 0) {
            fd_close(fd);
            return ERR_PTR(_ENOENT);
        }
    }
    struct stat opened;
    if (mount == g_fakefs_mount && is_under_bind_mount(path) && fstat(fd->real_fd, &opened) == 0) {
        struct host_identity id;
        host_identity(&opened, fd->real_fd, NULL, &id);
        inode_t checked = fd->fake_inode;
        bind_meta_reconcile(mount, path, &checked, NULL, &id, fd->real_fd, NULL);
        fd->fake_inode = checked;
    }
    return fakefs_opened(mount, fd);
}

static struct fd *fakefs_open(struct mount *mount, const char *path, int flags, int mode) {
    for (int tries = 0; tries < 1000; tries++) {
        struct fd *fd = fakefs_open_once(mount, path, flags, mode);
        if (fd != NULL)
            return fd;
        sched_yield();
    }
    return ERR_PTR(_ENOENT);
}

// WARNING: giant hack, just for file providerws
struct fd *fakefs_open_inode(struct mount *mount, ino_t inode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    db_ensure_txn(fs);
    sqlite3_stmt *stmt = fs->stmt.path_from_inode;
    sqlite3_bind_int64(stmt, 1, inode);
step:
    if (!db_exec(fs, stmt)) {
        db_reset(fs, stmt);
        db_rollback(fs);
        return ERR_PTR(_ENOENT);
    }
    const char *path = (const char *) sqlite3_column_text(stmt, 0);
    struct fd *fd = realfs.open(mount, path, O_RDWR_, 0);
    if (PTR_ERR(fd) == _EISDIR)
        fd = realfs.open(mount, path, O_RDONLY_, 0);
    if (PTR_ERR(fd) == _ENOENT)
        goto step;
    db_reset(fs, stmt);
    db_commit(fs);
    fd->fake_inode = inode;
    fd->ops = &fakefs_fdops;
    return fd;
}

static int fakefs_link(struct mount *mount, const char *src, const char *dst) {
    struct fakefs_db *fs = &mount->fakefs;
    /* A mount point is a relative host link in data/: linked elsewhere it
     * would resolve to another host directory. */
    if (is_bind_mount_point(src, true) || is_bind_mount_point(dst, false))
        return _EBUSY;
    /* A link to a file on a read-only mount would let it be written. */
    if (is_under_readonly_bind_mount(src) || is_under_readonly_bind_mount(dst))
        return _EROFS;
    /* A hard link across a mount's edge would keep the file reachable after
     * the folder is unmounted; Linux answers EXDEV across mounts too. */
    if (bind_mount_slot(src) != bind_mount_slot(dst))
        return _EXDEV;
    /* A file in a mounted folder has no row until it is first looked up. */
    if (is_under_bind_mount(src))
        bind_mount_ensure_inode(fs, mount, src);
    db_begin_write(fs);
    int denied = name_change_check(fs, dst, true, false);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    /* path_link aborts the process on a source without a row; refuse
     * instead, before the host link exists. */
    if (path_get_inode(fs, src) == 0) {
        db_rollback(fs);
        return _ENOENT;
    }
    int err = realfs.link(mount, src, dst);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    path_link(fs, src, dst);
    err = db_commit(fs);
    if (err < 0)
        realfs.unlink(mount, dst);
    return err;
}

// The file whose name is about to go. When no one has it open, its entry goes
// in the same transaction as the name, instead of in a second one after it
// (inode_check_orphaned), which would write to the disk again. inodes_lock
// comes before the database's lock, so it is looked up before the section
// that removes the name. An open since then has taken its reference to the
// inode and counted itself in fs->opened, or it will find the entry gone and
// look again (fakefs_opened).
struct removal {
    inode_t inode;
    uint64_t opened;
    bool in_use;
};

static struct removal removal_begin(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    struct removal removal;
    db_begin_read(fs);
    removal.inode = path_get_inode(fs, path);
    removal.opened = fs->opened;
    db_commit(fs);
    removal.in_use = removal.inode == 0 || inode_in_use(mount, removal.inode);
    return removal;
}

// In the section, once the name of inode is gone. Whether nothing is left to
// be done about the entry after it.
static bool removal_finish(struct fakefs_db *fs, const struct removal *removal, inode_t inode) {
    if (inode == 0)
        return true;
    if (inode != removal->inode || removal->in_use || fs->opened != removal->opened)
        return false;
    inode_try_cleanup(fs, inode); // unless it has another name
    return true;
}

static int fakefs_unlink(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_bind_mount_point(path, false))
        return _EBUSY;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    /* Auto-create entry if under bind mount so path_unlink won't die */
    if (is_under_bind_mount(path))
        bind_mount_ensure_inode(fs, mount, path);
    struct removal removal = removal_begin(mount, path);
    db_begin_write(fs);
    int denied = name_change_check(fs, path, false, true);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    struct host_identity id;
    bool bound = bind_names_begin(mount, path, &id);
    int err = realfs.unlink(mount, path);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    ino_t ino = path_unlink(fs, path);
    if (bound)
        bind_names_drop_locked(fs, ino, &id, NULL);
    bool finished = removal_finish(fs, &removal, ino);
    db_commit(fs);
    if (!finished)
        inode_check_orphaned(mount, ino);
    return 0;
}

static int fakefs_rmdir(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_bind_mount_point(path, false))
        return _EBUSY;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    /* Auto-create entry if under bind mount so path_unlink won't die */
    if (is_under_bind_mount(path))
        bind_mount_ensure_inode(fs, mount, path);
    struct removal removal = removal_begin(mount, path);
    db_begin_write(fs);
    int denied = name_change_check(fs, path, false, true);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    struct host_identity id;
    bool bound = bind_names_begin(mount, path, &id);
    int err = realfs.rmdir(mount, path);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    fake_db_places_changed(fs);
    ino_t ino = path_unlink(fs, path);
    if (bound)
        bind_names_drop_locked(fs, ino, &id, NULL);
    bool finished = removal_finish(fs, &removal, ino);
    db_commit(fs);
    if (!finished)
        inode_check_orphaned(mount, ino);
    return 0;
}

static int fakefs_rename2(struct mount *mount, const char *src, const char *dst, int flags);

static int fakefs_rename(struct mount *mount, const char *src, const char *dst) {
    return fakefs_rename2(mount, src, dst, 0);
}

static int fakefs_rename2(struct mount *mount, const char *src, const char *dst, int flags) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_bind_mount_point(src, true) || is_bind_mount_point(dst, true))
        return _EBUSY;
    if (is_under_readonly_bind_mount(src) || is_under_readonly_bind_mount(dst))
        return _EROFS;
    /* A mounted folder is another file system: moving a name across its
     * edge would carry host links the folder holds into the rest of the
     * tree. Linux answers EXDEV across mounts, and mv copies instead. */
    if (bind_mount_slot(src) != bind_mount_slot(dst))
        return _EXDEV;
    struct removal removal = removal_begin(mount, dst);
    db_begin_write(fs);
    int denied = name_change_check(fs, src, false, true);
    if (denied == 0)
        denied = name_change_check(fs, dst, true, true);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    ino_t replaced = path_get_inode(fs, dst);
    if ((flags & RENAME_NOREPLACE_) && replaced != 0) {
        db_rollback(fs);
        return _EEXIST;
    }
    // The host would replace the file of another name.
    if (replaced == 0 && !is_under_bind_mount(dst) && host_has_other(mount, src, dst)) {
        db_rollback(fs);
        return _EEXIST;
    }
    // Two names of one file: both stay, as POSIX has it. In a mounted folder
    // they may be two spellings of one name, which the host knows to change.
    if (!is_under_bind_mount(dst) && !(flags & RENAME_EXCHANGE_) && replaced != 0 && replaced == path_get_inode(fs, src)) {
        db_rollback(fs);
        return 0;
    }
    struct host_identity src_id, dst_id;
    bool src_bound = bind_names_begin(mount, src, &src_id), dst_bound = bind_names_begin(mount, dst, &dst_id);
    inode_t moved = src_bound ? path_get_inode(fs, src) : 0, covered = dst_bound ? replaced : 0;
    int err;
    if (flags & RENAME_EXCHANGE_) {
        // By way of a name no guest path can have: "//" is never in one.
        const char *aside = "//exchange";
        path_rename(fs, dst, aside);
        path_rename(fs, src, dst);
        path_rename(fs, aside, src);
        replaced = 0;
        err = realfs_exchange(mount, src, dst);
    } else {
        path_rename(fs, src, dst);
        err = realfs.rename(mount, src, dst);
    }
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    bind_names_drop_locked(fs, moved, &src_id, dst);
    if (covered != moved)
        bind_names_drop_locked(fs, covered, &dst_id, flags & RENAME_EXCHANGE_ ? src : NULL);
    bool finished = removal_finish(fs, &removal, replaced);
    err = db_commit(fs);
    if (err < 0) {
        // Back to the names the entries have. A file that was replaced is gone.
        if (flags & RENAME_EXCHANGE_)
            realfs_exchange(mount, src, dst);
        else
            realfs.rename(mount, dst, src);
        return err;
    }
    if (!finished)
        inode_check_orphaned(mount, replaced);
    return 0;
}

static int fakefs_symlink(struct mount *mount, const char *target, const char *link) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(link))
        return _EROFS;
    db_begin_write(fs);
    int denied = name_change_check(fs, link, true, false);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    // create a file containing the target
    int fd = realfs_host_openat(mount, link, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        db_rollback(fs);
        return fd;
    }
    ssize_t res = write(fd, target, strlen(target));
    int saved_errno = errno;
    close(fd);
    if (res < 0) {
        realfs.unlink(mount, link);
        db_rollback(fs);
        errno = saved_errno;
        return errno_map();
    }

    // customize the stat info so it looks like a link
    struct ish_stat ishstat;
    ishstat.mode = S_IFLNK | 0777; // symlinks always have full permissions
    ishstat.rdev = 0;
    new_owner(fs, link, &ishstat);
    bind_meta_made_locked(mount, link, path_create(fs, link, &ishstat));
    int err = db_commit(fs);
    if (err < 0)
        realfs.unlink(mount, link);
    return err;
}

static int fakefs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    mode_t_ real_mode = 0666;
    if (S_ISBLK(mode) || S_ISCHR(mode) || S_ISSOCK(mode))
        real_mode |= S_IFREG;
    else
        real_mode |= mode & S_IFMT;
    // An existing name fails with EEXIST and keeps its entry, as on Linux
    // (the app's start-up nodes go through generic_mknodat).
    db_begin_write(fs);
    int denied = name_change_check(fs, path, true, false);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    int err = realfs.mknod(mount, path, real_mode, 0);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    struct ish_stat stat;
    stat.mode = mode;
    new_owner(fs, path, &stat);
    stat.rdev = 0;
    if (S_ISBLK(mode) || S_ISCHR(mode))
        stat.rdev = dev;
    bind_meta_made_locked(mount, path, path_create(fs, path, &stat));
    err = db_commit(fs);
    if (err < 0)
        realfs.unlink(mount, path);
    return err;
}

// What a file's stat takes from the host. The rest is in its entry.
static void stat_from_host(struct statbuf *fake_stat, const struct stat *host, int fd) {
    memset(fake_stat, 0, sizeof(*fake_stat));
    fake_stat->dev = dev_fake_from_real(host->st_dev);
    fake_stat->blksize = host->st_blksize;
    fake_stat->blocks = host->st_blocks;
    fake_stat->size = host->st_size;
    fake_stat->nlink = host->st_nlink;
#ifdef __APPLE__
    // Darwin counts a folder's files too, see copy_stat (fs/real.c).
    if (S_ISDIR(host->st_mode))
        fake_stat->nlink = 1;
#endif
    fake_stat->atime = platform_stat_atime_sec(host);
    fake_stat->mtime = platform_stat_mtime_sec(host);
    fake_stat->ctime = platform_stat_ctime_sec(host);
    fake_stat->atime_nsec = platform_stat_atime_nsec(host);
    fake_stat->mtime_nsec = platform_stat_mtime_nsec(host);
    fake_stat->ctime_nsec = platform_stat_ctime_nsec(host);
    realfs_birth_time(fake_stat, host, fd);
}

static void stat_from_entry(struct statbuf *fake_stat, inode_t inode, const struct ish_stat *ishstat) {
    fake_stat->inode = inode;
    fake_stat->mode = ishstat->mode;
    fake_stat->uid = ishstat->uid;
    fake_stat->gid = ishstat->gid;
    fake_stat->rdev = ishstat->rdev;
}

static ssize_t link_text(struct mount *mount, const char *path, char *buf, size_t bufsize);

int fakefs_step(struct mount *mount, const char *path, char *link, size_t size, struct statbuf *stat) {
    if (is_under_bind_mount(path)) {
        int res = link != NULL ? (int) fakefs.readlink(mount, path, link, size) : _EINVAL;
        if (res < 0) {
            int err = fakefs.stat(mount, path, stat);
            if (err < 0)
                return err;
        }
        return res;
    }
    struct fakefs_db *fs = &mount->fakefs;
    struct ish_stat ishstat;
    inode_t inode;
    db_begin_read(fs);
    int res = _ENOENT;
    if (path_read_stat(fs, path, &ishstat, &inode)) {
        res = _EINVAL;
        if (link != NULL && S_ISLNK(ishstat.mode))
            res = (int) link_text(mount, path, link, size);
        stat_from_entry(stat, inode, &ishstat);
    }
    db_commit(fs);
    return res;
}

static int fakefs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    struct fakefs_db *fs = &mount->fakefs;
    /* For bind-mounted paths, stat the host path directly: the mount point
     * itself is a link in data/. The last component is not followed, so host
     * links show as links. The host call comes before the database lock: a
     * slow file provider must not hold up every other guest file access. */
    bool bound = false;
    int host_err = 0;
    struct stat real_stat;
    char host_stat_path[PATH_MAX];
    if (bind_mount_translate_path(path, host_stat_path, sizeof(host_stat_path))) {
        bound = true;
        if (host_stat_path[0] == '\0')
            host_err = _ENAMETOOLONG;
        else
            host_err = realfs_host_lstat(mount, path, &real_stat);
    }
    db_begin_read(fs);
    struct ish_stat ishstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_rollback(fs);
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            inode = bind_mount_ensure_inode(fs, mount, path);
            if (inode != 0) {
                db_begin_read(fs);
                bool made = path_read_stat(fs, path, &ishstat, &inode);
                db_commit(fs);
                if (!made)
                    return _ENOENT; // removed meanwhile
                int err = realfs.stat(mount, path, fake_stat);
                if (err < 0)
                    return err;
                stat_from_entry(fake_stat, inode, &ishstat);
                return 0;
            }
        }
        return _ENOENT;
    }
    int err;
    bool stale_link = false;
    if (bound) {
        if (host_err < 0) {
            db_commit(fs);
            return host_err;
        }
        stale_link = S_ISLNK(real_stat.st_mode) && !S_ISLNK(ishstat.mode);
        /* Match fstat's host identity and block metadata (OpenMinis 359a268d).
         * Guest ownership/mode/inode are overlaid from fakefs below. */
        stat_from_host(fake_stat, &real_stat, -1);
        err = 0;
    } else {
        err = realfs.stat(mount, path, fake_stat);
    }
    db_commit(fs);
    if (err < 0)
        return err;
    if (bound) {
        struct host_identity id;
        host_identity(&real_stat, -1, host_stat_path, &id);
        inode_t checked = inode;
        bind_meta_reconcile(mount, path, &checked, &ishstat, &id, -1, host_stat_path);
        inode = checked;
    }
    if (stale_link && bind_mount_note_symlink(fs, path))
        ishstat.mode = S_IFLNK | 0777;
    stat_from_entry(fake_stat, inode, &ishstat);
    return 0;
}

int fakefs_fstat_entry(struct fd *fd, struct statbuf *fake_stat) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    struct ish_stat ishstat;
    db_begin_read(fs);
    bool there = inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat);
    db_commit(fs);
    if (!there)
        return _ENOENT;
    stat_from_entry(fake_stat, fd->fake_inode, &ishstat);
    return 0;
}

static int fakefs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    // Not realfs_fstat: that asks the host for the path too, to tell what a
    // file in /dev stands for, and here the entry does.
    struct stat host;
    if (fstat(fd->real_fd, &host) < 0)
        return errno_map();
    stat_from_host(fake_stat, &host, fd->real_fd);
#ifdef __APPLE__
    if (S_ISDIR(host.st_mode) && realfs_dir_gone(fd))
        fake_stat->nlink = 0;
#endif
    return fakefs_fstat_entry(fd, fake_stat);
}

static void fake_stat_setattr(struct ish_stat *ishstat, struct attr attr) {
    switch (attr.type) {
        case attr_uid:
            ishstat->uid = attr.uid;
            ishstat->mode = setattr_chown_mode(ishstat->mode);
            break;
        case attr_gid:
            ishstat->gid = attr.gid;
            ishstat->mode = setattr_chown_mode(ishstat->mode);
            break;
        case attr_mode:
            ishstat->mode = (ishstat->mode & S_IFMT) | (attr.mode & ~S_IFMT);
            break;
        case attr_kill_priv:
            ishstat->mode = setattr_chown_mode(ishstat->mode);
            break;
        case attr_size:
            die("attr_size should be handled by realfs");
    }
}

// The change time is the host file's, which a chmod to the mode it has moves.
// A file of a mounted folder keeps its own: the change is not one to the
// user's file, and must not look like one to iCloud or a backup.
static void change_time_move(struct mount *mount, const char *path, struct fd *fd, bool bound) {
    struct stat host;
    if (bound)
        return;
    if (fd != NULL) {
        if (fstat(fd->real_fd, &host) == 0)
            fchmod(fd->real_fd, host.st_mode & 07777);
    } else if (realfs_host_lstat(mount, path, &host) == 0) {
        realfs_setattr(mount, path, make_attr(mode, host.st_mode & 07777));
    }
}

// Whether the file is in a mounted folder. fd's path is read into fd_path.
static bool change_is_bound(struct mount *mount, const char **path, struct fd *fd, char *fd_path) {
    if (bind_none() || mount != g_fakefs_mount)
        return false;
    if (fd != NULL)
        *path = realfs_getpath(fd, fd_path) == 0 ? fd_path : NULL;
    return *path != NULL && is_under_bind_mount(*path);
}

static int fakefs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    if (attr.type == attr_size)
        return realfs.setattr(mount, path, attr);
    db_begin_read(fs);
    struct ish_stat ishstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_rollback(fs);
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            inode = bind_mount_ensure_inode(fs, mount, path);
            if (inode != 0) {
                db_begin_read(fs);
                if (!path_read_stat(fs, path, &ishstat, &inode)) {
                    db_rollback(fs);
                    return _ENOENT; // removed meanwhile
                }
                int denied = setattr_check(ishstat.uid, ishstat.gid, &attr);
                if (denied < 0) {
                    db_rollback(fs);
                    return denied;
                }
                fake_stat_setattr(&ishstat, attr);
                inode_write_stat(fs, inode, &ishstat);
                db_commit(fs);
                return 0;
            }
        }
        return _ENOENT;
    }
    // Checked again here, against the entry the change is made to.
    int denied = setattr_check(ishstat.uid, ishstat.gid, &attr);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    fake_stat_setattr(&ishstat, attr);
    inode_write_stat(fs, inode, &ishstat);
    db_commit(fs);
    change_time_move(mount, path, NULL, change_is_bound(mount, &path, NULL, NULL));
    return 0;
}

static int fakefs_fsetattr(struct fd *fd, struct attr attr) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    /* fchmod and fchown on a file of a read-only mount; the descriptor's
     * path is the guest path, translated back from the host. */
    char path[MAX_PATH];
    if (!bind_none() && fd->mount == g_fakefs_mount && realfs_getpath(fd, path) == 0 && is_under_readonly_bind_mount(path))
        return _EROFS;
    if (attr.type == attr_size)
        return realfs.fsetattr(fd, attr);
    db_begin_write(fs);
    struct ish_stat ishstat;
    /* The entry may have been replaced since the open (bind_meta_reconcile). */
    if (!inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat)) {
        db_rollback(fs);
        return _ENOENT;
    }
    int denied = setattr_check(ishstat.uid, ishstat.gid, &attr);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    fake_stat_setattr(&ishstat, attr);
    inode_write_stat(fs, fd->fake_inode, &ishstat);
    int err = db_commit(fs);
    if (err < 0)
        return err;
    const char *name = NULL;
    change_time_move(fd->mount, NULL, fd, change_is_bound(fd->mount, &name, fd, path));
    return 0;
}

// Sets the times of a file of a mounted folder, by fd or by path. APFS moves
// the time a file was made back when the time it was changed is set to an
// earlier one, and by that time its record knows the file: the record is made
// again in the same section, if the entry was this file's before.
static int bind_set_times(struct mount *mount, const char *path, struct fd *fd, struct timespec atime,
        struct timespec mtime) {
    struct fakefs_db *fs = &mount->fakefs;
    char host_abs[PATH_MAX] = "";
    if (fd == NULL)
        bind_mount_translate_path(path, host_abs, sizeof(host_abs));
    int host_fd = fd != NULL ? fd->real_fd : -1;
    struct stat host;
    struct host_identity id;
    bool own = false;
    db_begin_write(fs);
    inode_t inode = fd != NULL ? fd->fake_inode : path_get_inode(fs, path);
    if (inode != 0 && (fd != NULL ? fstat(host_fd, &host) : realfs_host_lstat(mount, path, &host)) == 0) {
        host_identity(&host, host_fd, host_abs, &id);
        host_identity_add_birth(host_fd, host_abs, &id);
        own = bind_meta_verdict_locked(fs, inode, &id) <= BIND_META_RECORD;
    }
    int err = fd != NULL ? realfs_futime(fd, atime, mtime) : realfs_utime(mount, path, atime, mtime);
    if (err >= 0 && own && (fd != NULL ? fstat(host_fd, &host) : realfs_host_lstat(mount, path, &host)) == 0 &&
            (sqlite3_int64) host.st_dev == id.dev && (sqlite3_int64) host.st_ino == id.ino) {
        host_identity(&host, host_fd, host_abs, &id);
        host_identity_add_birth(host_fd, host_abs, &id);
        bind_meta_put_locked(fs, inode, &id);
    }
    // The times are set by now. Without the new record the file would lose
    // its owner and mode, so a full disk is told here too.
    int saved = db_commit(fs);
    return err < 0 ? err : saved;
}

static int fakefs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    char fd_path[MAX_PATH];
    const char *path = NULL;
    if (!change_is_bound(fd->mount, &path, fd, fd_path))
        return realfs_futime(fd, atime, mtime);
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    return bind_set_times(fd->mount, path, fd, atime, mtime);
}

static int fakefs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    if (!change_is_bound(mount, &path, NULL, NULL))
        return realfs_utime(mount, path, atime, mtime);
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    return bind_set_times(mount, path, NULL, atime, mtime);
}

// ===== extended attributes =====
//
// Kept in meta.db by inode (fs/fake-db.c), next to the owner and the mode, so
// they follow hard links and renames and go when the inode does. The same
// holds under a bind mount: the attributes a guest sets on a file of a
// mounted folder are the guest's own, like the mode it sets there. The host's
// attributes of such a file (Finder's, iCloud's, quarantine marks) are never
// shown, changed or copied, and other apps never see the guest's.

// Begins a section and finds the file's inode: 0, or an error with the
// section begun all the same. name is the attribute the call is about, NULL
// for all of them.
static int xattr_begin(struct mount *mount, const char *path, struct fd *fd, const char *name, bool write,
        inode_t *inode) {
    struct fakefs_db *fs = &mount->fakefs;
    if (write)
        db_begin_write(fs);
    else
        db_begin_read(fs);
    // The caller's stat has made the entry of a file under a bind mount.
    *inode = fd != NULL ? fd->fake_inode : path_get_inode(fs, path);
    struct ish_stat ishstat;
    if (*inode == 0 || !inode_read_stat_if_exist(fs, *inode, &ishstat))
        return _ENOENT;
    return fd != NULL || name == NULL ? 0 : xattr_check(ishstat.mode, ishstat.uid, ishstat.gid, name, write);
}

static ssize_t fakefs_getxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, void *value,
        size_t size) {
    inode_t inode;
    ssize_t res = xattr_begin(mount, path, fd, name, false, &inode);
    if (res == 0)
        res = inode_xattr_get(&mount->fakefs, inode, name, value, size);
    return db_finish(&mount->fakefs, res);
}

static ssize_t fakefs_listxattr(struct mount *mount, const char *path, struct fd *fd, char *list, size_t size) {
    inode_t inode;
    ssize_t res = xattr_begin(mount, path, fd, NULL, false, &inode);
    if (res == 0)
        res = inode_xattr_list(&mount->fakefs, inode, list, size, xattr_listed);
    return db_finish(&mount->fakefs, res);
}

// Sets name to value, or removes it when value is NULL.
static int xattr_change(struct mount *mount, const char *path, struct fd *fd, const char *name, const void *value,
        size_t size, int flags) {
    char fd_path[MAX_PATH];
    bool bound = change_is_bound(mount, &path, fd, fd_path);
    if (bound && is_under_readonly_bind_mount(path))
        return _EROFS;
    inode_t inode;
    int err = xattr_begin(mount, path, fd, name, true, &inode);
    if (err == 0)
        err = value != NULL ? inode_xattr_set(&mount->fakefs, inode, name, value, size, flags) :
                inode_xattr_remove(&mount->fakefs, inode, name);
    err = (int) db_finish(&mount->fakefs, err);
    if (err == 0)
        change_time_move(mount, path, fd, bound);
    return err;
}

static int fakefs_setxattr(struct mount *mount, const char *path, struct fd *fd, const char *name, const void *value,
        size_t size, int flags) {
    return xattr_change(mount, path, fd, name, value, size, flags);
}

static int fakefs_removexattr(struct mount *mount, const char *path, struct fd *fd, const char *name) {
    return xattr_change(mount, path, fd, name, NULL, 0, 0);
}

// The database gives an inode number again once its file is gone, and so does
// the host: a file is known by its host file's number and birth time too.
static int fakefs_handle_key(struct fd *fd, uint64_t *key) {
    struct stat host;
    if (fstat(fd->real_fd, &host) < 0)
        return errno_map();
    struct host_identity id;
    host_identity(&host, fd->real_fd, NULL, &id);
    host_identity_add_birth(fd->real_fd, NULL, &id);
    *key = ((uint64_t) id.ino * UINT64_C(0x9e3779b97f4a7c15)) ^ (uint64_t) id.birth_ns;
    return 0;
}

static int fakefs_handle_path(struct mount *mount, ino_t inode, char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    db_ensure_txn(fs);
    sqlite3_stmt *stmt = fs->stmt.path_from_inode;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64) inode);
    int err = _ENOENT;
    if (db_exec(fs, stmt)) {
        const char *found = (const char *) sqlite3_column_text(stmt, 0);
        if (found != NULL && strlen(found) < MAX_PATH) {
            strcpy(path, found);
            err = 0;
        }
    }
    db_reset(fs, stmt);
    db_commit(fs);
    return err;
}

static int fakefs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    db_begin_write(fs);
    int denied = name_change_check(fs, path, true, false);
    if (denied < 0) {
        db_rollback(fs);
        return denied;
    }
    int err = realfs.mkdir(mount, path, 0777);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    struct ish_stat ishstat;
    ishstat.mode = mode | S_IFDIR;
    ishstat.rdev = 0;
    new_owner(fs, path, &ishstat);
    bind_meta_made_locked(mount, path, path_create(fs, path, &ishstat));
    err = db_commit(fs);
    if (err < 0)
        realfs.rmdir(mount, path);
    return err;
}

static ssize_t file_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    // broken symlinks can't be included in an iOS app or else Xcode craps out
    int fd = realfs_host_openat(mount, path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    int err = read(fd, buf, bufsize);
    close(fd);
    if (err < 0)
        return errno_map();
    return err;
}

// The text of a link, which is a link or a file with the text on the host.
static ssize_t link_text(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    ssize_t res = realfs.readlink(mount, path, buf, bufsize);
    return res == _EINVAL ? file_readlink(mount, path, buf, bufsize) : res;
}

static ssize_t fakefs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_bind_mount(path))
        bind_mount_note_symlink(fs, path);
    db_begin_read(fs);
    struct ish_stat ishstat;
    if (!path_read_stat(fs, path, &ishstat, NULL)) {
        db_rollback(fs);
        return _ENOENT;
    }
    if (!S_ISLNK(ishstat.mode)) {
        db_rollback(fs);
        return _EINVAL;
    }
    ssize_t err = link_text(mount, path, buf, bufsize);
    db_commit(fs);
    return err;
}

// Where an open directory is, kept with its descriptor while no directory has
// been moved or removed (fake_db_places). Every path relative to the working
// directory or to a descriptor starts with it, and the host takes its time to
// tell (F_GETPATH). In the database's section.
struct fake_place {
    uint64_t places;
    char path[];
};

static int fakefs_getpath(struct fd *fd, char *buf) {
    if (!S_ISDIR(fd->type))
        return realfs_getpath(fd, buf);
    struct fakefs_db *fs = &fd->mount->fakefs;
    db_begin_read(fs);
    uint64_t places = fake_db_places(fs);
    struct fake_place *place = fd->fake_place;
    if (place != NULL && place->places == places) {
        strcpy(buf, place->path);
        db_commit(fs);
        return 0;
    }
    int err = realfs_getpath(fd, buf);
    // Other apps move the folders of a shared one without the database. A
    // directory that has been removed has no place.
    size_t len = err == 0 ? strlen(buf) : 0;
    bool removed = len >= 10 && strcmp(buf + len - 10, " (deleted)") == 0;
    if (err == 0 && places != 0 && !removed && !is_under_bind_mount(buf)) {
        place = realloc(place, sizeof(*place) + len + 1);
        if (place != NULL) {
            place->places = places;
            strcpy(place->path, buf);
            fd->fake_place = place;
        }
    }
    db_commit(fs);
    return err;
}

static int fakefs_close(struct fd *fd) {
    free(fd->fake_place);
    fd->fake_place = NULL;
    return realfs_close(fd);
}

static int fakefs_readdir(struct fd *fd, struct dir_entry *entry) {
    assert(fd->ops == &fakefs_fdops);
    int res;
retry:
    res = realfs_fdops.readdir(fd, entry);
    if (res <= 0)
        return res;

    // this is annoying
    char entry_path[MAX_PATH + 1 + NAME_MAX + 1];
    // A folder that is gone has no path, and Darwin gives none longer than
    // 1024 bytes.
    int err = fakefs_getpath(fd, entry_path);
    if (err < 0)
        return err;

    if (strcmp(entry->name, "..") == 0) {
        char *slash = strrchr(entry_path, '/');
        if (slash != NULL)
            *slash = '\0';
    } else if (strcmp(entry->name, ".") != 0) {
        strcat(entry_path, "/");
        strcat(entry_path, entry->name);
    }

    struct fakefs_db *fs = &fd->mount->fakefs;
    // Links, devices, FIFOs and sockets made in the guest are regular files
    // on the host, so the host's type is wrong for them: take the type
    // recorded in the database. Programs such as ripgrep trust d_type and
    // would otherwise open a link to a directory as a file. The mount point
    // of a shared folder is a host link recorded as a directory (or file).
    struct ish_stat ishstat;
    inode_t inode = 0;
    db_begin_read(fs);
    if ((entry->type == DT_REG || entry->type == DT_UNKNOWN || entry->type == DT_LNK) &&
            path_read_stat(fs, entry_path, &ishstat, &inode))
        entry->type = dirent_type_from_mode(ishstat.mode);
    else
        inode = path_get_inode(fs, entry_path);
    db_commit(fs);
    entry->inode = inode;

    if (entry->inode == 0) {
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(entry_path)) {
            entry->inode = bind_mount_ensure_inode(fs, fd->mount, entry_path);
        }
        /* Still no inode? Skip this entry to avoid crashes */
        if (entry->inode == 0)
            goto retry;
    }
    return res;
}

static struct fd_ops fakefs_fdops;
static void __attribute__((constructor)) init_fake_fdops() {
    fakefs_fdops = realfs_fdops;
    fakefs_fdops.readdir = fakefs_readdir;
    fakefs_fdops.close = fakefs_close;
}

/* ===== Public Bind Mount API ===== */

/* Creates the link root_fd/host_link -> host_path, relative so openat() can
 * follow it inside the iOS sandbox, which refuses absolute links. The link
 * must lead to exactly host_path: it is checked after creation and removed
 * when it leads anywhere else, so a miscomputed target can never expose a
 * host directory that was not shared. Returns 0, or -1 with errno set. */
static int create_relative_symlink(int root_fd, const char *host_link,
                                    const char *host_path) {
    char root_abs[PATH_MAX], host_real[PATH_MAX], parent[PATH_MAX], link_dir[PATH_MAX];
    char target[PATH_MAX], link_abs[PATH_MAX], resolved[PATH_MAX];
    if (platform_fd_get_path(root_fd, root_abs, sizeof(root_abs)) < 0 || realpath(host_path, host_real) == NULL)
        return -1;
    snprintf(link_abs, sizeof(link_abs), "%s/%s", root_abs, host_link);
    strlcpy(parent, link_abs, sizeof(parent));
    char *last_slash = strrchr(parent, '/');
    if (last_slash != NULL)
        *last_slash = '\0';
    /* Both ends canonical, so their common prefix is a real common ancestor. */
    if (realpath(parent, link_dir) == NULL ||
            compute_relative_path(link_dir, host_real, target, sizeof(target)) < 0) {
        errno = EINVAL;
        return -1;
    }
    if (symlinkat(target, root_fd, host_link) < 0)
        return -1;
    if (realpath(link_abs, resolved) == NULL || strcmp(resolved, host_real) != 0) {
        unlinkat(root_fd, host_link, 0);
        errno = EINVAL;
        return -1;
    }
    return 0;
}

/* Makes room for a mount's link at path: a link left by an earlier mount or
 * an empty directory is removed. Anything else stays, and the mount is
 * refused, so mounting never deletes guest files. */
static int clear_mount_point(int dir_fd, const char *path) {
    struct stat st;
    if (fstatat(dir_fd, path, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : errno_map();
    if (S_ISLNK(st.st_mode))
        return unlinkat(dir_fd, path, 0) < 0 ? errno_map() : 0;
    if (!S_ISDIR(st.st_mode))
        return _EEXIST;
    if (unlinkat(dir_fd, path, AT_REMOVEDIR) < 0)
        return errno == ENOTEMPTY || errno == EEXIST ? _ENOTEMPTY : errno_map();
    return 0;
}

/* Whether path is strictly below dir, by whole components. */
static bool bind_place_below(const char *path, const char *dir) {
    size_t len = strlen(dir);
    return len != 0 && strncmp(path, dir, len) == 0 && path[len] == '/';
}

/* Whether a folder mounted at linux_path (normalized) is for the login user:
 * below /mnt, below /media, or below that user's home. Anywhere else, such as
 * /opt, programs that root runs may be looked for, and the folder stays
 * root's. /mnt and /media themselves do not count. With a link on the way the
 * place is really another one, and does not count either. Call with
 * g_bind_change_lock held and no database section open. */
static bool bind_place_for_owner(const char *linux_path) {
    if (!bind_place_below(linux_path, "/mnt") && !bind_place_below(linux_path, "/media") &&
            !bind_place_below(linux_path, g_bind_owner_home))
        return false;
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;
    char above[PATH_MAX];
    for (const char *slash = strchr(linux_path + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        memcpy(above, linux_path, slash - linux_path);
        above[slash - linux_path] = '\0';
        // A link made in the guest is a file on the host; a mounted folder
        // is a folder here, as it is for the guest.
        struct stat host;
        if (realfs_host_lstat(g_fakefs_mount, above, &host) < 0 || !S_ISDIR(host.st_mode))
            return false;
        struct ish_stat entry;
        ino_t inode;
        db_begin_read(fs);
        bool link = path_read_stat(fs, above, &entry, &inode) && !S_ISDIR(entry.mode);
        db_commit(fs);
        if (link)
            return false;
    }
    return true;
}

/* Whether the owner of the mount point at path is decided, and with settle,
 * records that it is. The record is what lets a later chown to root stay: the
 * login user is given a mount point once. Without the table (no space to
 * upgrade the database) every point counts as decided. In a database
 * transaction. */
static bool bind_point_settled(struct fakefs_db *fs, const char *path, bool settle) {
    sqlite3_stmt *stmt = NULL;
    const char *sql = settle ? "insert or ignore into bind_points (path) values (?)" :
            "select 1 from bind_points where path = ?";
    bool settled = true;
    if (sqlite3_prepare_v2(fs->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, path, -1, SQLITE_TRANSIENT);
        settled = sqlite3_step(stmt) == (settle ? SQLITE_DONE : SQLITE_ROW);
    } else if (settle) {
        settled = false;
    }
    sqlite3_finalize(stmt);
    return settled;
}

/* Gives the mount point at linux_path, whose entry is *point, to the login
 * user, unless it is at no place of theirs (for_owner; nothing is recorded
 * then, so that other places can be added later), that was done before,
 * or the entry is no longer what mounting itself wrote: root's, with one of its four modes. Returns whether *point
 * changed. In a database transaction. */
static bool bind_point_own(struct fakefs_db *fs, const char *linux_path, bool for_owner, struct ish_stat *point) {
    if (!for_owner || bind_point_settled(fs, linux_path, false))
        return false;
    bool untouched = point->uid == 0 && point->gid == 0 &&
            (point->mode == (S_IFDIR | 0755) || point->mode == (S_IFDIR | 0555) ||
             point->mode == (S_IFREG | 0644) || point->mode == (S_IFREG | 0444));
    host_rwlock_rdlock(&g_bind_lock);
    uid_t_ uid = g_bind_owner_uid, gid = g_bind_owner_gid;
    host_rwlock_unlock(&g_bind_lock);
    if (untouched && uid == 0)
        return false; // no login user yet
    if (!bind_point_settled(fs, linux_path, true) || !untouched)
        return false;
    point->uid = uid;
    point->gid = gid;
    return true;
}

/* Sets the meta.db mode of the mount point, creating the entry if needed. */
static void bind_mount_set_top_mode(const char *linux_path, uint32_t top_mode, bool for_owner) {
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;
    db_begin_write(fs);
    // The directory that was there has given way to the link.
    fake_db_places_changed(fs);
    inode_t ino = path_get_inode(fs, linux_path);
    if (ino == 0) {
        struct ish_stat ishstat = {.mode = top_mode, .uid = 0, .gid = 0, .rdev = 0};
        bind_point_own(fs, linux_path, for_owner, &ishstat);
        path_create(fs, linux_path, &ishstat);
    } else {
        struct ish_stat prev;
        if (inode_read_stat_if_exist(fs, ino, &prev)) {
            bind_point_own(fs, linux_path, for_owner, &prev);
            prev.mode = top_mode;
            inode_write_stat(fs, ino, &prev);
        }
    }
    db_commit(fs);
}

int fakefs_bind_set_owner(uid_t_ uid, uid_t_ gid, const char *home) {
    if (uid == (uid_t_) -1 || gid == (uid_t_) -1)
        return _EINVAL;
    pthread_mutex_lock(&g_bind_change_lock);
    if (home == NULL || normalize_bind_path(home, g_bind_owner_home, sizeof(g_bind_owner_home)) < 0 ||
            !bind_place_below(g_bind_owner_home, "/home"))
        g_bind_owner_home[0] = '\0';
    bind_write_lock();
    g_bind_owner_uid = uid;
    g_bind_owner_gid = uid != 0 ? gid : 0;
    host_rwlock_unlock(&g_bind_lock);
    // The table changes only with g_bind_change_lock held.
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (g_fakefs_mount == NULL || !g_bind_mounts[i].active)
            continue;
        struct fakefs_db *fs = &g_fakefs_mount->fakefs;
        struct ish_stat point;
        bool for_owner = bind_place_for_owner(g_bind_mounts[i].path);
        bind_write_lock();
        g_bind_mounts[i].for_owner = for_owner;
        host_rwlock_unlock(&g_bind_lock);
        db_begin_write(fs);
        inode_t ino = path_get_inode(fs, g_bind_mounts[i].path);
        if (ino != 0 && inode_read_stat_if_exist(fs, ino, &point) &&
                bind_point_own(fs, g_bind_mounts[i].path, for_owner, &point))
            inode_write_stat(fs, ino, &point);
        db_commit(fs);
    }
    pthread_mutex_unlock(&g_bind_change_lock);
    return 0;
}

static int bind_mount_locked(const char *requested_path, const char *host_path, bool read_only) {
    if (g_fakefs_mount == NULL)
        return _ENODEV;
    char linux_path[PATH_MAX];
    if (normalize_bind_path(requested_path, linux_path, sizeof(linux_path)) < 0)
        return _EINVAL;

    /* Verify host path exists (directory or regular file) */
    struct stat st;
    if (stat(host_path, &st) < 0)
        return _ENOENT;
    bool is_file_mount = S_ISREG(st.st_mode);
    if (!S_ISDIR(st.st_mode) && !is_file_mount)
        return _ENOENT;

    /* Resolve symlinks in host_path so it matches what F_GETPATH returns.
     * e.g. ~/Library/GroupContainersAlias/... -> ~/Library/Group Containers/... */
    char resolved_host[PATH_MAX];
    if (realpath(host_path, resolved_host) != NULL)
        host_path = resolved_host;

    /* The meta.db mode of the mount point follows the read-only flag, which
     * may have changed even when the host path did not. */
    uint32_t dir_mode = read_only ? 0555 : 0755;
    uint32_t file_mode = read_only ? 0444 : 0644;
    uint32_t top_mode = is_file_mount ? (S_IFREG | file_mode) : (S_IFDIR | dir_mode);

    host_rwlock_rdlock(&g_bind_lock);
    int slot = -1, free_slot = -1;
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (g_bind_mounts[i].active && strcmp(g_bind_mounts[i].path, linux_path) == 0)
            slot = i;
        else if (!g_bind_mounts[i].active && free_slot < 0)
            free_slot = i;
    }
    bool same_host = slot >= 0 && strcmp(g_bind_mounts[slot].host_path, host_path) == 0;
    host_rwlock_unlock(&g_bind_lock);
    if (slot < 0 && free_slot < 0)
        return _ENOMEM;

    /* The point is cleared first and the entry made active before the link
     * exists, as fakefs_bind_unmount removes the link before deactivating:
     * while the link exists the entry is active, so no path at or below the
     * point runs without the bind logic (EBUSY for the point itself). */
    const char *host_link = fix_path(linux_path);
    if (!same_host) {
        int err = clear_mount_point(g_fakefs_mount->root_fd, host_link);
        if (err < 0)
            return err;
    }

    bool for_owner = bind_place_for_owner(linux_path);
    bind_write_lock();
    struct fakefs_bind_mount *entry = &g_bind_mounts[slot >= 0 ? slot : free_slot];
    if (slot < 0) {
        strlcpy(entry->path, linux_path, sizeof(entry->path));
        entry->path_len = (int) strlen(linux_path);
    }
    strlcpy(entry->host_path, host_path, sizeof(entry->host_path));
    entry->host_path_len = (int) strlen(host_path);
    entry->read_only = read_only;
    entry->for_owner = for_owner;
    bind_set_active_locked(entry, true);
    host_rwlock_unlock(&g_bind_lock);

    /* Create the symlink data/<linux_path> -> <host_path>, relative so it
     * can be followed inside the iOS sandbox. */
    if (!same_host && create_relative_symlink(g_fakefs_mount->root_fd, host_link, host_path) < 0) {
        bind_write_lock();
        bind_set_active_locked(entry, false);
        host_rwlock_unlock(&g_bind_lock);
        return _EINVAL;
    }

    db_begin_write(&g_fakefs_mount->fakefs);
    g_bind_all_recorded = false; // entries of an earlier session may be back
    db_commit(&g_fakefs_mount->fakefs);
    bind_mount_set_top_mode(linux_path, top_mode, for_owner);
    return 0;
}

int fakefs_bind_mount(const char *linux_path, const char *host_path, bool read_only) {
    pthread_mutex_lock(&g_bind_change_lock);
    int err = bind_mount_locked(linux_path, host_path, read_only);
    pthread_mutex_unlock(&g_bind_change_lock);
    return err;
}

/* Forgets the guest metadata of a mount point and everything below it, so a
 * later mount there starts from the host's files. */
static void bind_mount_forget_metadata(const char *linux_path) {
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;
    char prefix[PATH_MAX + 1];
    snprintf(prefix, sizeof(prefix), "%s/", linux_path);
    static const char *const sql[2] = {
        "select inode from paths where path = ?1 or substr(path, 1, ?3) = ?2",
        "delete from paths where path = ?1 or substr(path, 1, ?3) = ?2",
    };
    inode_t *inodes = NULL;
    size_t count = 0, capacity = 0;
    db_begin_write(fs);
    for (int i = 0; i < 2; i++) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(fs->db, sql[i], -1, &stmt, NULL) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            break;
        }
        sqlite3_bind_blob(stmt, 1, linux_path, (int) strlen(linux_path), SQLITE_TRANSIENT);
        sqlite3_bind_blob(stmt, 2, prefix, (int) strlen(prefix), SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 3, (int) strlen(prefix));
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (count == capacity) {
                size_t grown = capacity ? capacity * 2 : 64;
                inode_t *more = realloc(inodes, grown * sizeof(*inodes));
                if (more == NULL)
                    break;
                inodes = more;
                capacity = grown;
            }
            inodes[count++] = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_stmt *points = NULL;
    if (sqlite3_prepare_v2(fs->db, "delete from bind_points where path = ?", -1, &points, NULL) == SQLITE_OK) {
        sqlite3_bind_text(points, 1, linux_path, -1, SQLITE_TRANSIENT);
        sqlite3_step(points);
    }
    sqlite3_finalize(points);
    // The delete above bypasses the primitives: no cached path may survive it.
    fake_db_cache_forget_paths(fs);
    db_commit(fs);
    for (size_t i = 0; i < count; i++)
        inode_check_orphaned(g_fakefs_mount, inodes[i]);
    free(inodes);
}

/* Removes the mount, its link in the root filesystem, also when it was not
 * mounted in this session, and its guest metadata. Returns _ENOENT when it
 * was not mounted. */
int fakefs_bind_unmount(const char *requested_path) {
    if (g_fakefs_mount == NULL)
        return _ENODEV;
    char linux_path[PATH_MAX];
    if (normalize_bind_path(requested_path, linux_path, sizeof(linux_path)) < 0)
        return _EINVAL;

    pthread_mutex_lock(&g_bind_change_lock);
    /* The link goes first: while it exists the entry stays active, so no
     * path below the point reaches the folder without the bind logic. */
    struct stat st;
    const char *host_link = fix_path(linux_path);
    bool linked = fstatat(g_fakefs_mount->root_fd, host_link, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode);
    if (linked)
        unlinkat(g_fakefs_mount->root_fd, host_link, 0);
    bind_write_lock();
    int slot = -1;
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (g_bind_mounts[i].active && strcmp(g_bind_mounts[i].path, linux_path) == 0) {
            bind_set_active_locked(&g_bind_mounts[i], false);
            slot = i;
        }
    }
    host_rwlock_unlock(&g_bind_lock);
    if (slot >= 0 || linked)
        bind_mount_forget_metadata(linux_path);
    pthread_mutex_unlock(&g_bind_change_lock);
    if (slot >= 0)
        fsnotify_bind_unmounted(linux_path); // IN_UNMOUNT, IN_IGNORED
    return slot >= 0 ? 0 : _ENOENT;
}

static int fakefs_mount(struct mount *mount) {
    char db_path[PATH_MAX];
    strcpy(db_path, mount->source);
    char *basename = strrchr(db_path, '/') + 1;
    assert(strcmp(basename, "data") == 0);
    strcpy(basename, "meta.db");

    // do this now so rebuilding can use root_fd
    int err = realfs.mount(mount);
    if (err < 0)
        return err;

    err = fake_db_init(&mount->fakefs, db_path, mount->root_fd);
    if (err < 0) {
        close(mount->root_fd);
        return err;
    }

    /* Store global reference for bind mount API */
    g_fakefs_mount = mount;
    bind_write_lock();
    memset(g_bind_mounts, 0, sizeof(g_bind_mounts));
    atomic_store_explicit(&g_bind_active, 0, memory_order_release);
    host_rwlock_unlock(&g_bind_lock);

    return 0;
}

static int fakefs_umount(struct mount *mount) {
    if (mount == g_fakefs_mount)
        bind_meta_finalize();
    int err = fake_db_deinit(&mount->fakefs);
    if (err != SQLITE_OK) {
        printk("sqlite failed to close: %d\n", err);
    }
    /* return realfs.umount(mount); */
    return 0;
}

static void fakefs_inode_orphaned(struct mount *mount, ino_t inode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    inode_try_cleanup(fs, inode);
    db_commit(fs);
}

const struct fs_ops fakefs = {
    .name = "fake", .magic = 0x66616b65,
    .mount = fakefs_mount,
    .umount = fakefs_umount,
    .statfs = realfs_statfs,
    .open = fakefs_open,
    .readlink = fakefs_readlink,
    .link = fakefs_link,
    .unlink = fakefs_unlink,
    .rename = fakefs_rename,
    .rename2 = fakefs_rename2,
    .handle_key = fakefs_handle_key,
    .handle_path = fakefs_handle_path,
    .symlink = fakefs_symlink,
    .mknod = fakefs_mknod,

    .close = fakefs_close,
    .stat = fakefs_stat,
    .fstat = fakefs_fstat,
    .flock = realfs_flock,
    .setattr = fakefs_setattr,
    .fsetattr = fakefs_fsetattr,
    .getpath = fakefs_getpath,
    .utime = fakefs_utime,
    .futime = fakefs_futime,
    .getxattr = fakefs_getxattr,
    .setxattr = fakefs_setxattr,
    .listxattr = fakefs_listxattr,
    .removexattr = fakefs_removexattr,

    .mkdir = fakefs_mkdir,
    .rmdir = fakefs_rmdir,

    .inode_orphaned = fakefs_inode_orphaned,
};

bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size) {
    return bind_mount_translate_path(path, out_path, out_size);
}
