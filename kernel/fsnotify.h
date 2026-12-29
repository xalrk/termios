#ifndef KERNEL_FSNOTIFY_H
#define KERNEL_FSNOTIFY_H

// File-change notification (inotify) for the guest.
//
// Guest-initiated changes are reported from the VFS call sites in
// fs/generic.c, fs/fd.c, fs/dir.c and kernel/fs.c. Changes made outside the
// emulator to host directories that back guest paths can be reported by an
// optional host-watch backend (see struct fsnotify_host_backend below).
//
// Every hook is guarded by fsnotify_active(), a single relaxed atomic load,
// so the VFS pays nothing else while no watch exists.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct fd;
struct mount;

// inotify(7) bits. The values are part of the Linux ABI and are the same on
// every architecture.
#define IN_ACCESS_        0x00000001u
#define IN_MODIFY_        0x00000002u
#define IN_ATTRIB_        0x00000004u
#define IN_CLOSE_WRITE_   0x00000008u
#define IN_CLOSE_NOWRITE_ 0x00000010u
#define IN_OPEN_          0x00000020u
#define IN_MOVED_FROM_    0x00000040u
#define IN_MOVED_TO_      0x00000080u
#define IN_CREATE_        0x00000100u
#define IN_DELETE_        0x00000200u
#define IN_DELETE_SELF_   0x00000400u
#define IN_MOVE_SELF_     0x00000800u
#define IN_UNMOUNT_       0x00002000u
#define IN_Q_OVERFLOW_    0x00004000u
#define IN_IGNORED_       0x00008000u
#define IN_ONLYDIR_       0x01000000u
#define IN_DONT_FOLLOW_   0x02000000u
#define IN_EXCL_UNLINK_   0x04000000u
#define IN_MASK_CREATE_   0x10000000u
#define IN_MASK_ADD_      0x20000000u
#define IN_ISDIR_         0x40000000u
#define IN_ONESHOT_       0x80000000u
#define IN_ALL_EVENTS_    0x00000fffu
#define IN_CLOSE_         (IN_CLOSE_WRITE_ | IN_CLOSE_NOWRITE_)

// Size of the fixed part of struct inotify_event (wd, mask, cookie, len).
#define FSNOTIFY_EVENT_SIZE 16

// Defaults match a stock Linux kernel; /proc/sys/fs/inotify/* changes them.
#define FSNOTIFY_DEFAULT_MAX_QUEUED_EVENTS 16384
#define FSNOTIFY_DEFAULT_MAX_USER_INSTANCES 128
#define FSNOTIFY_DEFAULT_MAX_USER_WATCHES 65536

// Number of existing watches. Hooks test this before doing anything else.
extern atomic_uint fsnotify_watch_count;
static inline bool fsnotify_active(void) {
    return atomic_load_explicit(&fsnotify_watch_count, memory_order_relaxed) != 0;
}

// Identity of one directory entry, captured around a namespace operation.
// `mount` is NULL when nothing on that mount is watched.
struct fsnotify_obj {
    struct mount *mount;
    ino_t dir;      // inode of the parent directory (valid if has_dir)
    ino_t ino;      // inode of the entry itself (valid if has_ino)
    bool has_dir, has_ino, isdir;
    unsigned nlink;
    unsigned long gen; // namespace generation before the lookup
    char name[256];
};

// `path` is relative to `mount` (as returned by find_mount_and_trim_path).
// Fills obj; leaves obj->mount NULL if no watch on that mount can be affected.
// Must be called without any lock that the filesystem's stat takes.
void fsnotify_lookup(struct mount *mount, const char *path, struct fsnotify_obj *obj);

// Namespace hooks, called after the operation succeeded. `before` objects come
// from fsnotify_lookup() taken before the operation.
void fsnotify_created(struct mount *mount, const char *path);
// O_CREAT/O_TRUNC opens: reports IN_CREATE from the lookup made before the
// open when the file was new, and records the entry in the new descriptor so
// that its later events need no path lookup.
void fsnotify_opened(const struct fsnotify_obj *before, struct fd *fd);
void fsnotify_linked(const struct fsnotify_obj *src, struct mount *mount, const char *dst_path);
void fsnotify_unlinked(const struct fsnotify_obj *before);
void fsnotify_renamed(const struct fsnotify_obj *src, const struct fsnotify_obj *dst);
void fsnotify_path_changed(struct mount *mount, const char *path, uint32_t mask);

// struct fd's fsnotify_flags
#define FSNOTIFY_FD_OPENED 1    // opened by open(2): IN_CLOSE_* on last close
#define FSNOTIFY_FD_TRUNCATED 2 // O_TRUNC truncated an existing file

// Where an open file was last found in the namespace, so that events on it
// need no path lookup until a rename or unlink anywhere changes the
// namespace generation. Allocated by fsnotify_fd_event(), freed by fd_close().
struct fsnotify_fd_cache;

// Open-file hooks: IN_OPEN, IN_ACCESS, IN_MODIFY, IN_ATTRIB and IN_CLOSE_*.
// The event goes to the file's own watches and to its parent directory.
void fsnotify_fd_event(struct fd *fd, uint32_t mask);

// Watches on a fakefs bind mount (a folder mounted from the Files app) end
// with IN_UNMOUNT and IN_IGNORED when it is unmounted, as on Linux: its files
// get new inode numbers if it is mounted again. inotify_add_watch records the
// guest path of such watches; fakefs_bind_unmount reports the mount point.
void fsnotify_note_bind_path(struct mount *mount, ino_t ino, const char *guest_path);
void fsnotify_bind_unmounted(const char *mount_point);
// Watches do not keep a file system busy (sys_umount2): the mount references
// held by watches on the mount, and, when it is unmounted, IN_UNMOUNT and
// IN_IGNORED to each of them, which drops those references. The count may be
// taken under mounts_lock; fsnotify_mount_unmounting must run without it.
unsigned fsnotify_mount_watch_refs(struct mount *mount);
void fsnotify_mount_unmounting(struct mount *mount);

// Called when the last reference to an inode_data goes away; delivers a
// deferred IN_DELETE_SELF for a file that was unlinked while open.
void fsnotify_inode_released(struct mount *mount, ino_t ino);

// fcntl F_NOTIFY on the descriptor f of fd, with the DN_* bits what.
int dnotify_set(struct fd *fd, int f, uint32_t what);
// Ends it when the program with that descriptor table asked for it, or
// whoever did with table NULL.
struct fdtable;
void dnotify_forget(struct fd *fd, struct fdtable *table);

// ---------------------------------------------------------------------------
// Host-watch backend
//
// Guest operations are always reported by the hooks above. A backend adds
// reports of changes made by other host processes (on iOS: other apps or the
// Files app editing a mounted folder; on Linux: anything editing a realfs or
// bind-mounted host path).
//
// A backend only says "something may have changed here". The core does the
// rest for every backend alike: it waits until reports for a target have been
// quiet for fsnotify_host_settle_ms (at most fsnotify_host_max_delay_ms after
// the first one), compares a snapshot of the directory (names, host inode,
// type, size, times) and reports the differences. Extra, merged, late or
// reordered reports are therefore harmless; a lost report delays the change
// until the next report for that target.
//
// Contract:
//  - watch(host_fd, is_dir, target) starts observing the object open as
//    host_fd. The descriptor belongs to the core and stays open until the
//    backend's last reference to the target is released. A backend that
//    keeps using the target or the descriptor after watch() returns takes a
//    reference with fsnotify_host_target_retain() and drops it with
//    fsnotify_host_target_release() when it is done (for a dispatch source:
//    in its cancel handler). Returns a non-NULL handle, or NULL when the
//    object cannot be observed; the core then compares the target on a timer.
//    watch() must not block and must not call back into fsnotify.
//  - unwatch(handle) stops observing. It must not wait for reports in
//    progress; reports that arrive after it are ignored.
//  - From any thread except a guest thread holding VFS locks, the backend
//    calls fsnotify_host_event(target, name) when the object may have changed
//    (`name`, the changed entry, may be NULL), and fsnotify_host_overflow()
//    when it knows it lost reports. Both return at once.
// The default is no backend: only guest-initiated changes are reported.
struct fsnotify_host_target;
struct fsnotify_host_backend {
    const char *name;
    void *(*watch)(int host_fd, bool is_dir, struct fsnotify_host_target *target);
    void (*unwatch)(void *handle);
};
// Install before the first watch is created; NULL removes the backend for
// watches created afterwards.
void fsnotify_set_host_backend(const struct fsnotify_host_backend *backend);
void fsnotify_host_event(struct fsnotify_host_target *target, const char *name);
void fsnotify_host_overflow(struct fsnotify_host_target *target);
void fsnotify_host_target_retain(struct fsnotify_host_target *target);
void fsnotify_host_target_release(struct fsnotify_host_target *target);
// The host path the target was opened from (for presenter-style APIs).
const char *fsnotify_host_target_path(struct fsnotify_host_target *target);
// While suspended (the app is in the background without a keep-alive),
// reports are ignored and no comparison runs; on resume every target is
// compared once, so changes made meanwhile are still reported.
void fsnotify_host_set_suspended(bool suspended);
bool fsnotify_host_suspended(void);
#if defined(__linux__)
// Host inotify backend for Linux builds. It is used when no backend was set
// and ISH_FSNOTIFY_HOST=1 is in the emulator's environment.
extern const struct fsnotify_host_backend fsnotify_linux_backend;
#endif

#define FSNOTIFY_DEFAULT_MAX_HOST_WATCHES 256
#define FSNOTIFY_DEFAULT_HOST_SETTLE_MS 50
#define FSNOTIFY_DEFAULT_HOST_MAX_DELAY_MS 250
// Timed comparisons of host objects past the cap: 0 (the default) is off,
// so those objects report guest changes only; otherwise at least 1000 ms.
#define FSNOTIFY_DEFAULT_HOST_POLL_MS 0
// Writes to max_host_watches above this are refused: each host watch holds a
// host descriptor, and the guest must not be able to use up the app's. A
// backend lowers it at install to what the process can afford.
#define FSNOTIFY_HOST_WATCH_CEILING 1024
extern atomic_uint fsnotify_host_watch_ceiling;
extern atomic_uint fsnotify_max_host_watches;
extern atomic_uint fsnotify_host_settle_ms;
extern atomic_uint fsnotify_host_max_delay_ms;
extern atomic_uint fsnotify_host_poll_ms;

// What watching costs, shown in /proc/sys/fs/inotify/stats.
struct fsnotify_stats {
    atomic_ulong host_watched;     // host targets observed by the backend
    atomic_ulong host_polled;      // host targets compared on a timer
    atomic_ulong host_reports;     // backend reports received
    atomic_ulong host_comparisons; // snapshot comparisons
    atomic_ulong host_wakeups;     // wake-ups of the comparison worker
    atomic_ulong host_events;      // events found by comparisons
    atomic_ulong overflows;        // IN_Q_OVERFLOW sent for lost precision
    atomic_ulong resyncs;          // resumptions after a suspension
};
extern struct fsnotify_stats fsnotify_stats;

// ---------------------------------------------------------------------------
// Limits (shared by all guest users of this emulator instance).
extern atomic_uint fsnotify_max_queued_events;
extern atomic_uint fsnotify_max_user_instances;
extern atomic_uint fsnotify_max_user_watches;

// ---------------------------------------------------------------------------
// Internal interface, also used by the native unit test.
struct fsnotify_group;
struct fsnotify_group *fsnotify_group_new(void);
// Calls show for each watch of the group, for /proc/PID/fdinfo.
void fsnotify_group_each(struct fsnotify_group *group,
        void (*show)(void *data, int wd, ino_t ino, uint32_t mask), void *data);
// The guest fd woken by poll_wakeup() when events arrive.
void fsnotify_group_attach_fd(struct fsnotify_group *group, struct fd *fd);
void fsnotify_group_close(struct fsnotify_group *group);
// Adds or updates a watch on (mount, ino). Returns wd or a negative error.
// Consumes one reference to mount. host_path, if not NULL, is the host
// object behind the inode, for the host-watch backend.
int fsnotify_group_add_watch(struct fsnotify_group *group, struct mount *mount,
        ino_t ino, bool isdir, uint32_t mask, const char *host_path);
int fsnotify_group_rm_watch(struct fsnotify_group *group, int wd);
// Delivers mask to the watches of (mount, dir) with name and then to the
// watches of (mount, ino) without a name. Either inode may be omitted.
void fsnotify_deliver(struct mount *mount, bool has_dir, ino_t dir, const char *name,
        bool has_ino, ino_t ino, uint32_t mask, uint32_t cookie);
// Copies whole inotify_event records into buf, waiting for one unless
// nonblock. Returns bytes, _EAGAIN, _EINTR, or _EINVAL if the first record
// does not fit.
ssize_t fsnotify_group_read(struct fsnotify_group *group, void *buf, size_t size, bool nonblock);
size_t fsnotify_group_pending_bytes(struct fsnotify_group *group);
unsigned fsnotify_group_pending_events(struct fsnotify_group *group);
uint32_t fsnotify_next_cookie(void);

#endif
