# File-change notification (inotify)

The emulated kernel implements `inotify_init1`, `inotify_add_watch`,
`inotify_rm_watch`, `read`, `poll`/`epoll` readiness and `FIONREAD` for inotify
descriptors. Watchers in the guest (file watchers in dev servers, test runners,
`inotifywait`, BusyBox `inotifyd`, Node's `fs.watch`, Python programs using the
system calls directly) receive events for changes that guest processes make on
every guest filesystem. An optional host-watch backend adds changes made outside
the emulator to host directories that back guest paths.

Before this implementation, `kernel/inotify.c` returned watch descriptor 1 for
every call and never queued an event.

## Files

| Path | Contents |
|---|---|
| `kernel/fsnotify.h` | Event bits, VFS hook declarations, host-watch backend interface, limits. |
| `kernel/fsnotify.c` | Watch registry, per-instance queues, VFS hooks, host snapshots, Linux host backend, `/proc/sys/fs/inotify`. |
| `kernel/inotify.c` | System calls and the inotify file descriptor operations. |
| `tests/arm64/fsnotify/` | Unit test, guest fixtures, tool acceptance script and runner. |
| `.github/workflows/fsnotify-tests.yml` | CI on `ubuntu-24.04-arm`, with a run against the base commit for comparison. |

The hooks are single guarded calls in `fs/generic.c` (create, link, unlink,
rmdir, rename, symlink, mknod, mkdir, setattr, utime, `O_CREAT`/`O_TRUNC`
opens), `kernel/fs.c` (open, read, write and their vector and positional forms,
`sendfile`, `copy_file_range`, `fchmod`, `fchown`, `ftruncate`, `fallocate`),
`fs/dir.c` (`getdents`), `fs/fd.c` (last close) and `fs/inode.c` (release of an
inode that was unlinked while open).

## Semantics

Behaviour follows inotify(7) and, where the manual page is silent, the Linux
kernel. The guest fixture `guest-watch.c` prints every event it receives; CI
runs it natively on the runner and under the emulator and requires identical
output.

- **Watches per inode.** A watch is keyed by the pair (mount, inode number), the
  same identity `fs/inode.c` uses. Hard links and other paths to one inode
  return the same watch descriptor. Adding a watch for an inode that already has
  one in the same instance replaces its mask, or ORs it with `IN_MASK_ADD`;
  `IN_MASK_CREATE` returns `EEXIST`; both flags together return `EINVAL`.
  Descriptors start at 1 per instance and are allocated cyclically, so a removed
  descriptor is not reused until the counter wraps.
- **Arguments.** `inotify_init1` accepts `IN_NONBLOCK` and `IN_CLOEXEC`. A mask
  with no known bit returns `EINVAL`; a mask with only flag bits creates a watch
  that reports nothing. `IN_ONLYDIR` returns `ENOTDIR` for a non-directory,
  `IN_DONT_FOLLOW` watches a symbolic link itself, and read permission on the
  object is required (`EACCES`).
- **Events.** `IN_ACCESS`, `IN_MODIFY`, `IN_ATTRIB`, `IN_CLOSE_WRITE`,
  `IN_CLOSE_NOWRITE`, `IN_OPEN`, `IN_MOVED_FROM` and `IN_MOVED_TO` (one cookie per
  rename), `IN_CREATE`, `IN_DELETE`, `IN_DELETE_SELF`, `IN_MOVE_SELF`,
  `IN_IGNORED` and `IN_Q_OVERFLOW`. Child events go to the parent directory's
  watches with the entry name, then to the child's own watches without a name.
  `IN_ISDIR` marks directories, except on `IN_DELETE_SELF` and `IN_MOVE_SELF`,
  where Linux never sets it.
- **Order.** Removing the last link reports `IN_ATTRIB` (link count), then
  `IN_DELETE_SELF` and `IN_IGNORED` on the object, then `IN_DELETE` in the
  parent. A file that is still open keeps its watches until the last
  descriptor closes, as on Linux. A rename reports `IN_MOVED_FROM`,
  `IN_MOVED_TO`, `IN_ATTRIB` on a replaced target, `IN_MOVE_SELF`, then the
  replaced target's `IN_DELETE_SELF`. Renaming a name onto another link of the
  same inode reports nothing. An `O_TRUNC` open of an existing file reports
  `IN_OPEN` then `IN_MODIFY`, the order of Linux 6.9 and later.
- **Removal.** `inotify_rm_watch`, `IN_ONESHOT` after its first event, and the
  death of the inode queue `IN_IGNORED`. Events already queued stay readable.
- **Queue.** An event identical to the newest queued one (same descriptor,
  mask, cookie and name) is merged. Each instance holds at most
  `max_queued_events` events; the next one is dropped and a single
  `IN_Q_OVERFLOW` record with descriptor -1 is queued until the reader drains
  the queue.
- **Reading.** `read` returns whole records. The name is padded with zero bytes
  to a multiple of 16, including its terminator, and `len` gives the padded
  size. A buffer too small for the first record returns `EINVAL`. An empty queue
  blocks, returns `EAGAIN` with `O_NONBLOCK`, and a blocked read returns `EINTR`
  on a signal. `FIONREAD` returns the number of bytes queued.
- **Readiness.** The descriptor is readable for `poll`, `select` and `epoll`
  (level and edge triggered) while events are queued; every new event wakes
  waiters.

### Limits

| File | Default | Meaning |
|---|---|---|
| `/proc/sys/fs/inotify/max_queued_events` | 16384 | Queue length of instances created after a change. |
| `/proc/sys/fs/inotify/max_user_instances` | 128 | Open inotify instances (`EMFILE` beyond it). |
| `/proc/sys/fs/inotify/max_user_watches` | 65536 | Watches (`ENOSPC` beyond it). |

The files accept decimal values from root. The limits count every guest user
of one emulator instance together.

### Differences from Linux

| Linux | Here | Reason |
|---|---|---|
| Unmounting a watched filesystem reports `IN_UNMOUNT` and `IN_IGNORED`. | A watch holds a mount reference, so `umount` returns `EBUSY` until the watches are removed. `IN_UNMOUNT` is never reported. | Keeps `fs/mount.c` unchanged; guest unmounts are rare. |
| `execve` reports `IN_OPEN`, `IN_ACCESS` and `IN_CLOSE_NOWRITE` for the program. | Only descriptors opened through `open`/`openat` report open and close. | Internal opens (exec, `chdir`) share one VFS path; the guest-visible calls are the ones tools rely on. |
| Without `IN_EXCL_UNLINK`, a file that was unlinked while open still reports events to its old parent directory. | Events for an open file reach the parent only while the file's current path still leads to it, so `IN_EXCL_UNLINK` is in effect for every watch. | The parent is found from the descriptor's current path. |
| `utimensat` reports `IN_ACCESS` or `IN_MODIFY` when it sets only one timestamp. | Always `IN_ATTRIB`. | The VFS passes both times. |
| `sendfile` and `copy_file_range` report `IN_ACCESS` on the source. | Only `IN_MODIFY` on the destination. | Optional event; keeps the copy loops simple. |
| `chown` on any filesystem reports `IN_ATTRIB`. | No event on realfs mounts. | `chown` on realfs succeeds without changing anything. |
| Limits are per real user. | Per emulator instance. | Guest users share one host process. |
| A watched inode stays pinned in memory. | A watch keys on the inode number. If an object is deleted where the emulator cannot see it (outside the emulator, without a host backend), a new object that reuses the number on that mount matches the old watch. | `fs/inode.c` keeps inode data only while something holds it open. |

## Host changes

Guest operations pass through the emulated VFS, so they are reported exactly.
Changes made by other host processes to host-backed directories (realfs
mounts and fakefs bind mounts; on iOS a folder from the Files app, on Linux a
directory given with `ISH_BIND_MOUNTS` or `-r`) need a host watcher. The core
defines a backend interface for that; without a backend, only guest changes are
reported.

When a watch is created on a host-backed inode and a backend is installed, the
core opens the host object, takes a snapshot (for a directory: each entry's
name, host inode number, type, size, modification and change times, link
count) and hands the descriptor to the backend. When the backend reports a
change, the core compares a fresh snapshot with the stored one and reports the
differences: new names as `IN_CREATE`, removed names as `IN_DELETE`, a name that
disappears while another with the same host inode appears as an
`IN_MOVED_FROM`/`IN_MOVED_TO` pair, size or modification time changes as
`IN_MODIFY`, other metadata changes as `IN_ATTRIB`, and the loss of the watched
object as `IN_DELETE_SELF` followed by `IN_IGNORED`. Every guest event on a
host-backed watch updates the snapshot entry it concerns, so the backend's
later report of the guest's own change finds nothing new.

Consequences of comparing snapshots:

- Several outside changes to one entry between two comparisons are reported as
  one event: a file created and written by another program within the settle
  time is reported as `IN_CREATE` only.
- Outside opens, reads and closes are not reported.
- A guest change and an outside change to the same entry inside one settle
  time can merge into one event.

### Linux backend

Linux builds contain a backend that uses one host inotify instance and one
thread. It is installed when no other backend was set and the emulator's
environment contains `ISH_FSNOTIFY_HOST=1`:

```sh
ISH_FSNOTIFY_HOST=1 ISH_BIND_MOUNTS='/mnt/src=/home/me/src:rw' \
  ./build-arm64-linux/ish -f ./alpine-arm64-fakefs /bin/sh
```

The thread waits until the host has been quiet for 50 ms (at most 250 ms after
the first change) before it asks the core to compare, so that the echo of a
guest change arrives after the guest's own snapshot update.

### iOS backend contract

An app-side backend is a `struct fsnotify_host_backend` passed to
`fsnotify_set_host_backend()` before the first watch is created (for example
next to the bind-mount setup in the app delegate). It must provide:

- `watch(host_fd, is_dir, target)`: start observing the object behind
  `host_fd`, a descriptor opened read-only by the core and valid until
  `unwatch` returns. Return an opaque non-NULL handle, or NULL when the object
  cannot be observed. It must not call back into fsnotify before returning.
- `unwatch(handle)`: stop observing. When it returns, no call for that target
  may be running or start later; a backend built on dispatch sources cancels
  the source and waits for its cancel handler (or performs the cancellation
  synchronously on the source's serial queue).
- From any thread and without emulator locks held, call
  `fsnotify_host_event(target, name)` whenever the object may have changed.
  `name` is the changed entry if known, otherwise NULL. Extra or merged calls
  are harmless; the core compares snapshots.

Suitable iOS sources, from cheapest: a `DISPATCH_SOURCE_TYPE_VNODE` source
(kqueue `EVFILT_VNODE`) on the descriptor with `DISPATCH_VNODE_WRITE`,
`DELETE`, `RENAME`, `ATTRIB`, `EXTEND` and `LINK`. On a directory these fire
when entries are added, removed or renamed. They do not fire when the content of
an existing file inside the directory changes; a backend that needs those
changes can also watch the regular files of a watched directory, or register an
`NSFilePresenter` for the folder, whose `presentedSubitemDidChange(at:)` covers
coordinated writes by other apps and the Files app. A security-scoped bookmark
must stay accessed while the source is active. The backend should batch
reports for a few tens of milliseconds, like the Linux one, and must keep the
default when it cannot observe a folder: guest changes are still reported.

## Locking and cost

The lock order is stated at the top of `kernel/fsnotify.c`:
`host_target->lock`, then `registry_lock`, then the queue lock of one
instance; and separately `wake_lock`, then the poll locks, then the queue lock.
While the registry or a queue is locked, the code never calls into a
filesystem, never takes `mounts_lock` or `inodes_lock` and never wakes pollers.
Lookups run before the registry is locked; wakeups, mount releases and backend
teardown are collected and run after it is unlocked. A blocked reader waits on
the instance's own condition variable, and a reader's descriptor is detached
from its queue under `wake_lock` before the descriptor is freed.

Each VFS hook first checks `fsnotify_active()`, a relaxed load of the global
watch count, so the VFS does no other work while nothing is watched. The
small-buffer `read`/`write` fast path for realfs descriptors in
`kernel/calls.c` falls back to the hooked path while watches exist.

When watches exist, an operation on a mount without watches costs one registry
lookup. A namespace operation on a watched mount also costs one or two `stat`
calls for the parent directory. An event on an open file (write, read, close)
needs the file's parent entry; it is found once through the descriptor's path
and cached in the descriptor until a rename or unlink anywhere, an outside
change seen by a host backend, or a period without watches invalidates it.

Memory is bounded by the limits: at most `max_queued_events` records per
instance (each record holds at most a 255-byte name), `max_user_watches`
watches and `max_user_instances` instances.

## Testing

```sh
CC=clang make build-arm64-linux
bash tests/arm64/fsnotify/run.sh unit    # queue, masks, coalescing, overflow, limits, threads
bash tests/arm64/fsnotify/run.sh guest   # fixture: native Linux vs fakefs, tmpfs, bind mount, realfs; stress
bash tests/arm64/fsnotify/run.sh host    # outside changes through the Linux backend
sh tests/arm64/fsnotify/tools.sh /tmp/t inotifyd inotifywait node python entr
```

`run.sh` needs an AArch64 Linux host, `musl-gcc` (Ubuntu `musl-tools`) for
the static guest fixtures (threads of static glibc programs do not start under
the emulator: `pthread_create` returns `EINVAL`), and an Alpine fakefs (`ROOTFS`, default
`alpine-arm64-fakefs`). The guest tmpfs implements only create, mkdir, read
and write, so the tmpfs run of the fixture is reported without being required
to match. `tools.sh` runs inside the guest after
`apk add inotify-tools nodejs python3 entr`, and natively as a reference.
`.github/workflows/fsnotify-tests.yml` runs all of them, runs the guest fixture
against the base commit, and runs the existing VFS regression targets on both
the base commit and this branch.
