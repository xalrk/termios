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

## On the phone

Programs that watch files work on folders mounted from the Files app: a dev
server or `node --watch` reloads, `entr` or `watchexec` reruns a command, and
`inotifywait -m` prints events when a file in the mounted folder is saved in
another app (an editor, the Files app, a git client pulling). Changes made in
the terminal are reported at once; changes made by other apps arrive within
about a quarter of a second while TermiOS is in the foreground or held alive
by a keep-alive. Changes made while TermiOS is suspended are reported when it
returns to the foreground. `cat /proc/sys/fs/inotify/stats` shows how many
folders are watched and what that costs.

### Device checklist

Not yet run on a device. On an iPhone, with a folder mounted at `/mnt/work`
from the Mounts screen:

1. `apk add inotify-tools`, then `inotifywait -m -r /mnt/work` in one terminal
   session.
2. In another app (an editor, or the Files app's Quick Look markup), edit and
   save a file in that folder. Expect `MODIFY`, or `DELETE` then `CREATE` of
   the same name for an editor that saves atomically, within a second.
3. In the Files app, create, rename and delete a file there. Expect `CREATE`,
   `MOVED_FROM`/`MOVED_TO` and `DELETE`.
4. Create a file from the terminal (`touch /mnt/work/x`): exactly one
   `CREATE` (no second event from the backend).
5. `echo /mnt/work/file.txt | entr -n echo changed` and
   `node --watch /mnt/work/app.js` (`apk add entr nodejs`): saving the file in
   another app reruns the command or restarts the program.
6. Repeat 2 and 3 with folders from On My iPhone, iCloud Drive (also edit the
   file on another device and wait for it to sync) and a third-party provider
   such as Working Copy.
7. Switch to another app for a minute without a keep-alive, change a file
   there, come back: the change is reported after returning.
8. `cat /proc/sys/fs/inotify/stats` before and after: `host_watched` counts
   the watched folders, `host_polled` those past the cap.

## Files

| Path | Contents |
|---|---|
| `kernel/fsnotify.h` | Event bits, VFS hook declarations, host-watch backend interface, limits. |
| `kernel/fsnotify.c` | Watch registry, per-instance queues, VFS hooks, host snapshots, Linux host backend, `/proc/sys/fs/inotify`. |
| `kernel/inotify.c` | System calls and the inotify file descriptor operations. |
| `app/FsnotifyBackend.m` | iOS host backend: dispatch vnode sources and file presenters. |
| `tests/arm64/fsnotify/` | Unit tests, guest fixtures, tool acceptance script, macOS backend test and runners. |
| `.github/workflows/fsnotify-tests.yml` | CI on `ubuntu-24.04-arm` (with a run against the base commit) and on macOS. |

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
- **Close during a read.** `read` and `write` hold the open file for the whole
  call, as on Linux: when another thread closes the descriptor, a read blocked
  on it stays blocked and returns the next event.
- **Readiness.** The descriptor is readable for `poll`, `select` and `epoll`
  (level and edge triggered) while events are queued; every new event wakes
  waiters.

### Limits

| File | Default | Meaning |
|---|---|---|
| `/proc/sys/fs/inotify/max_queued_events` | 16384 | Queue length of instances created after a change. |
| `/proc/sys/fs/inotify/max_user_instances` | 128 | Open inotify instances (`EMFILE` beyond it). |
| `/proc/sys/fs/inotify/max_user_watches` | 65536 | Watches (`ENOSPC` beyond it). |
| `/proc/sys/fs/inotify/max_host_watches` | 256; on iOS a quarter of the descriptor limit | Host objects watched by the backend; past it, objects report guest changes only (or are compared on a timer, see `host_poll_ms`). Values above a ceiling are refused: 1024, and on iOS the value set at start, so the guest cannot use up the app's descriptors. TermiOS only. |
| `/proc/sys/fs/inotify/host_poll_ms` | 0 (off) | Opt-in timed comparison of host objects past the cap, every that many milliseconds (at least 1000). TermiOS only. |
| `/proc/sys/fs/inotify/stats` | | Read-only counters, see below. TermiOS only. |

The files accept decimal values from root. The limits count every guest user
of one emulator instance together.

`stats` lists `watches`, `instances`, `host_backend`, `host_suspended`,
`host_watched` and `host_polled` (current host targets), and the totals
`host_reports` (reports from the backend), `host_comparisons`,
`host_wakeups` (wake-ups of the comparison worker), `host_events`,
`overflows` (`IN_Q_OVERFLOW` sent because precision was lost) and `resyncs`.

### Differences from Linux

| Linux | Here | Reason |
|---|---|---|
| Unmounting a watched filesystem reports `IN_UNMOUNT` and `IN_IGNORED`. | Removing a folder mounted from the Files app (a fakefs bind mount) does this for the watches added under it. For other mounts, a watch holds a mount reference, so `umount` returns `EBUSY` until the watches are removed. | Keeps `fs/mount.c` unchanged; guest unmounts of other filesystems are rare. A remounted folder's files get new inode numbers, so old watches could not follow them. |
| `execve` reports `IN_OPEN`, `IN_ACCESS` and `IN_CLOSE_NOWRITE` for the program. | Only descriptors opened through `open`/`openat` report open and close. | Internal opens (exec, `chdir`) share one VFS path; the guest-visible calls are the ones tools rely on. |
| Without `IN_EXCL_UNLINK`, a file that was unlinked while open still reports events to its old parent directory. | Events for an open file reach the parent only while the file's current path still leads to it, so `IN_EXCL_UNLINK` is in effect for every watch. | The parent is found from the descriptor's current path. |
| `utimensat` reports `IN_ACCESS` or `IN_MODIFY` when it sets only one timestamp. | Always `IN_ATTRIB`. | The VFS passes both times. |
| `sendfile` and `copy_file_range` report `IN_ACCESS` on the source. | Only `IN_MODIFY` on the destination. | Optional event; keeps the copy loops simple. |
| `chown` on any filesystem reports `IN_ATTRIB`. | No event on realfs mounts. | `chown` on realfs succeeds without changing anything. |
| Limits are per real user. | Per emulator instance. | Guest users share one host process. |
| A watched inode stays pinned in memory. | A watch keys on the inode number. If an object is deleted where the emulator cannot see it (outside the emulator, without a host backend), a new object that reuses the number on that mount matches the old watch. | `fs/inode.c` keeps inode data only while something holds it open. |

## Host changes

Guest operations pass through the emulated VFS, so they are reported exactly.
Changes made by other host processes to host-backed directories (fakefs bind
mounts such as Files folders mounted from the Mounts screen, `mount -t ios`
mounts and realfs mounts) need a host watcher: a backend. Without one, only
guest changes are reported.

### What the core does for every backend

When a watch is created on a host-backed inode and a backend is installed, the
core opens the host object (event-only, `O_EVTONLY`, where the host has it, so
the descriptor does not keep a removable volume busy), takes a snapshot (for a
directory: each entry's name, host inode number, type, size, modification and
change times, link count) and hands the descriptor to the backend. A backend
only reports that something may have changed. The core then:

- **Coalesces.** A report marks the target dirty. A worker thread compares it
  once reports have been quiet for 50 ms, and at the latest 250 ms after the
  first report, so a burst of thousands of changes costs a few comparisons.
  Extra, duplicated, late or reordered reports are harmless; a lost report
  only delays a change until the next report for that directory.
- **Compares.** New names become `IN_CREATE`, removed names `IN_DELETE`, a
  name that disappears while another with the same host inode appears an
  `IN_MOVED_FROM`/`IN_MOVED_TO` pair with one cookie, size or modification
  time changes `IN_MODIFY`, other metadata changes `IN_ATTRIB`. When the
  watched object itself is gone, its remaining entries are reported deleted,
  then `IN_DELETE_SELF` and `IN_IGNORED`.
- **Filters the guest's own changes.** Every guest event on a host-backed
  watch updates the snapshot entry it concerns, so the backend's later report
  of the same change finds nothing new.
- **Caps descriptors.** Each watched host object holds one descriptor. Past
  `max_host_watches` (or when the backend cannot watch an object), the object
  gets no descriptor and no snapshot and reports guest changes only, and its
  inotify instance receives `IN_Q_OVERFLOW` once (not once per watch), which
  tools treat as "rescan". Setting `host_poll_ms` instead compares those
  objects by path at that interval; that costs a directory scan each time, so
  it is off by default.
- **Suspends.** While suspended (the app is in the background without a
  keep-alive), nothing is compared; on resume every target is compared once,
  so changes made in the meantime are reported.
- **Sleeps when idle.** The worker waits without a timeout while nothing is
  dirty and no target is on the timer, so idle watches cost no wake-ups.

Consequences of comparing snapshots: several outside changes to one entry
between two comparisons are reported as one event (a file created and written
within the settle time is reported as `IN_CREATE` only); outside opens, reads
and closes are not reported; a guest change and an outside change to the same
entry inside one settle time can merge into one event.

### iOS backend

`app/FsnotifyBackend.m` is installed at boot from `app/AppDelegate.m`. It sets
the host watch cap to a quarter of the app's soft descriptor limit (at least
16, at most 256): with a soft limit of 256 that is 64 directories watched by
vnode sources and presenters; further directories report guest changes only,
and the guest cannot raise the cap past that value.

Every watched host directory or file gets a `DISPATCH_SOURCE_TYPE_VNODE`
source (write, delete, rename, attributes, extend, link, revoke) on the core's
descriptor, and every watched directory an `NSFilePresenter`. A vnode source
on a directory fires when its entry list changes; it does not fire when a file
inside is rewritten in place. Coordinated writers tell presenters about that
case too.

| Folder | Seen | Not seen |
|---|---|---|
| On My iPhone (another app's Documents, a local folder picked in Files) | Files added, removed or renamed, by any app; atomic saves (a new file renamed over the old one: most editors), reported as `IN_DELETE` then `IN_CREATE` of the name; in-place saves by coordinated writers (the Files app, `UIDocument`-based editors); any change to a file that is watched itself | In-place writes by apps that do not use file coordination, to a file that is not watched itself, until the folder's next report |
| iCloud Drive | As above; remote changes once iCloud has written them to the local copy (it coordinates, so presenters hear them) | Changes to items that stay evicted (not downloaded) until they are downloaded |
| Third-party file providers (Working Copy, cloud storage apps) | As above for changes the provider applies with coordination or by writing the local files | Remote changes that the provider has not yet materialized locally |
| USB drives, SMB shares | Changes made through this device | Changes made by other computers on a share (iOS receives no notification for them) |

Presenters implement only the notification methods. Methods that make other
writers wait for this app (relinquishing, accommodating a deletion, saving)
are not implemented, so a suspended TermiOS never delays another app's save.

The mount code in `app/iOSFS.m` holds the security-scoped access of each
mounted folder for as long as it is mounted; the backend neither starts nor
stops it. A watch on a folder that is unmounted later keeps its descriptor
until the watch goes; its reports then end.

Every callback runs on one private serial queue at utility priority, never on
the main thread. Starting and stopping a watch never waits: the guest thread
creates the source and returns; registration, the presenter decision (which
can ask the provider) and cancellation run on the queue, and the target is
released by the source's cancel handler.

When the app enters the background without a keep-alive (`keepalive_held()` is
false), the backend suspends every source and removes the presenters, and the
core stops comparing. When it returns to the foreground, sources resume,
presenters come back and every watched folder is compared once.

### Linux backend

Linux builds contain a backend that uses one host inotify instance and one
reader thread. It is installed when no other backend was set and the
emulator's environment contains `ISH_FSNOTIFY_HOST=1`:

```sh
ISH_FSNOTIFY_HOST=1 ISH_BIND_MOUNTS='/mnt/src=/home/me/src:rw' \
  ./build-arm64-linux/ish -f ./alpine-arm64-fakefs /bin/sh
```

It passes every host event to the core, which coalesces them as above; a host
`IN_Q_OVERFLOW` becomes `fsnotify_host_overflow()` for every target.

### Backend contract

A backend is a `struct fsnotify_host_backend` passed to
`fsnotify_set_host_backend()` before the first watch is created:

- `watch(host_fd, is_dir, target)` starts observing the object open as
  `host_fd`, which belongs to the core and stays open until the backend's last
  reference to the target is released. A backend that keeps using the target
  or the descriptor after `watch()` returns calls
  `fsnotify_host_target_retain()`, and `fsnotify_host_target_release()` when
  it is done (for a dispatch source, in its cancel handler). It returns a
  non-NULL handle, or NULL when the object cannot be observed; the core then
  compares the target on the timer. It must not block or call back into
  fsnotify.
- `unwatch(handle)` stops observing without waiting for reports in progress;
  reports that arrive afterwards are ignored.
- From any thread, `fsnotify_host_event(target, name)` reports a possible
  change (`name` may be NULL) and `fsnotify_host_overflow(target)` reports
  that reports were lost. Both return at once.
- `fsnotify_host_set_suspended()` stops and restarts comparisons around
  periods when the host cannot report.

The coalescing, cap, timer and suspension logic is shared by all backends and
tested with a fake backend in `tests/arm64/fsnotify/host-core.c`.

### Cost

Measured on the macOS runner (`run-macos.sh wakeups`, Apple silicon) with
the dispatch-source backend; process wake-ups from `proc_pid_rusage`
(interrupt and package-idle wake-ups), the worker's from `host_wakeups`:

| Watched directories | Process wake-ups/s, idle | Worker wake-ups/s, idle | Process wake-ups/s, burst of 2,000 files in 2 s |
|---|---|---|---|
| none | 0.20 | | |
| 1 | 0.30 | 0 | 23 |
| 50 | 0.20 | 0 | 18 |
| 300 | 0.30 | 0 | 16 |

Idle watches cost nothing measurable: sources sleep in the kernel and the
worker waits without a timeout. During a burst the worker takes every target
due within 25 ms in one wake-up. These numbers set the defaults: a settle time
of 50 ms and a maximum delay of 250 ms keep the latency of an outside save
under about a quarter of a second, and timed comparisons are off by default
because, unlike sources, they cost a directory scan per interval even when
nothing changes. A 5,000-file burst in one directory took two comparisons.


## Locking and cost

The lock order is stated at the top of `kernel/fsnotify.c`:
`host_target->lock`, then `host_lock` (the comparison worker's list), then
`registry_lock`, then the queue lock of one instance; and separately
`wake_lock`, then the poll locks, then the queue lock.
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

Paired runs on `ubuntu-24.04-arm` (`tests/arm64/fsnotify/bench.sh`, the
base build against this one, medians of five) with no watch: write +1.3 %,
read +1.5 %, open +1.5 %, stat +1.3 %, create and unlink 0 %. Reads and writes
pay the descriptor reference held for the call. With a watch on another
directory of the same filesystem: write +6 %, read +9 %, open +35 %, create and
unlink +25 %; stat is unchanged.

Memory is bounded by the limits: at most `max_queued_events` records per
instance (each record holds at most a 255-byte name), `max_user_watches`
watches and `max_user_instances` instances.

## Testing

```sh
CC=clang make build-arm64-linux
bash tests/arm64/fsnotify/run.sh unit    # queue, masks, coalescing, overflow, limits, threads;
                                         # host logic with a fake backend
bash tests/arm64/fsnotify/run-macos.sh events   # on macOS: the dispatch-source backend
bash tests/arm64/fsnotify/run-macos.sh wakeups  # on macOS: wake-up measurements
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
`host-core.c` drives the shared host logic with a fake backend that drops,
delays, duplicates and reorders reports. `macos-backend.c` builds the core
with `harness-stubs.c` (the few kernel symbols it needs) and the real
`app/FsnotifyBackend.m`, changes a temporary directory with ordinary file
calls, and checks the events the guest would read: create, atomic save,
in-place writes (to a watched file, and coordinated in a watched folder),
rename, delete, a burst of 5,000 files and their removal, a directory replaced
by another, background suspension with and without a keep-alive, the watched
directory deleted and recreated, and the cap fallback.
`.github/workflows/fsnotify-tests.yml` runs all of them, runs the guest fixture
against the base commit, and runs the existing VFS regression targets on both
the base commit and this branch.
