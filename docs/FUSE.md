# FUSE

TermiOS implements the kernel side of FUSE (Filesystem in Userspace) inside its user-space Linux kernel. An unmodified guest daemon such as `sshfs`, `rclone mount` or a libfuse example opens `/dev/fuse`, mounts a `fuse` filesystem and serves requests; every guest process then sees an ordinary mounted directory. No host support, root on the phone or kernel extension is involved: the device, the request queue and the filesystem type are all part of the emulated kernel.

| Path | Role |
|---|---|
| `fs/fuse_kernel.h` | Protocol definitions: the Linux 7.3.3 UAPI header `include/uapi/linux/fuse.h` (protocol 7.46), used under its BSD-2-Clause licence |
| `fs/fuse.h` | Connection and request structures, lock order |
| `fs/fuse_dev.c` | `/dev/fuse` (character device 10:229): request queue, read and write, INIT, interrupts, forgets, abort |
| `fs/fuse.c` | The `fuse` filesystem type: path-based VFS operations translated into FUSE requests, node and entry cache |
| `tests/arm64/fuse/` | Raw-protocol test daemon and client, acceptance stages for libfuse, sshfs, git and rclone |
| `.github/workflows/fuse-tests.yml` | Runs the stages on `ubuntu-24.04-arm`, natively and in the guest |

## Design

### Wire protocol

Every request is one `read(2)` from `/dev/fuse`: a 40-byte `fuse_in_header` (`len`, `opcode`, `unique`, `nodeid`, `uid`, `gid`, `pid`) followed by opcode-specific arguments. Every reply is one `write(2)` or `writev(2)`: a 16-byte `fuse_out_header` (`len`, `error`, `unique`) followed by the reply arguments when `error` is zero. `error` is a negative Linux errno. A reply whose `unique` is zero is a notification from the daemon (`error` carries the notification code).

`unique` values are even and increase by two. A reply with bit 0 set answers an `FUSE_INTERRUPT` request for the request with the same id minus that bit (as in Linux `fs/fuse/dev.c`).

The device enforces the Linux rules that daemons depend on:

- a read buffer smaller than `FUSE_MIN_READ_BUFFER` (8192 bytes) fails with `EINVAL`; a request larger than the buffer fails its waiter with `EIO` (`E2BIG` for `SETXATTR`);
- a write whose header length differs from the write size fails with `EINVAL`; an unknown `unique` fails with `ENOENT` (libfuse ignores this, it means the request was interrupted and withdrawn);
- an error reply that carries a payload, or a fixed-size reply of the wrong size, fails the write with `EINVAL` and the request with `EIO`;
- after the connection is aborted, reads fail with `ENODEV` (libfuse treats this as unmount and leaves its loop), writes with `ENOENT` and `poll(2)` reports `POLLERR` (libfuse uses that at unmount time).

### Mount handshake

libfuse 3 (`lib/mount.c`, `fuse_mount_sys`) opens `/dev/fuse` with `O_RDWR | O_CLOEXEC` and calls

```text
mount(fsname, mountpoint, "fuse.<subtype>", MS_NOSUID | MS_NODEV,
      "fd=N,rootmode=40000,user_id=U,group_id=G[,default_permissions][,allow_other][,max_read=M]")
```

If that `mount(2)` fails with `EPERM`, libfuse falls back to the setuid helper `fusermount3`, which mounts the same way and passes the descriptor back over a Unix socket with `SCM_RIGHTS` (`_FUSE_COMMFD`). Go programs that use the bazil/anacrolix FUSE packages, `rclone mount` among them, always go through `fusermount3`.

The guest runs as root, so the direct `mount(2)` succeeds and `fusermount3` is only needed by programs that insist on it; this kernel supports `SCM_RIGHTS` on Unix sockets, so that path works too. `sys_mount` accepts `fuse.<subtype>` as `fuse` (the subtype is not recorded, so `/proc/mounts` shows `fuse`). The `fuse` filesystem's mount hook parses the options (Linux requires `fd`, `rootmode`, `user_id` and `group_id`; unknown options fail with `EINVAL`), looks up the descriptor in the caller's table, checks that it is an unbound `/dev/fuse`, binds it to a new connection and queues `FUSE_INIT`. The hook does not wait: as in Linux, requests made before the INIT reply wait for it.

libfuse does not touch `/etc/mtab` unless `/run/mount/utab` exists, so nothing else runs at mount time. At unmount it closes its descriptor, then calls `umount2(mountpoint, MNT_DETACH)` (root) or `fusermount3 -u`.

### INIT negotiation

The kernel advertises protocol **7.31** (Linux 5.4). libfuse 3.18 replies with its own minor (7.45) and both sides use the lower one, which fixes every structure at its 7.31 size: `fuse_init_in` is the 16-byte form without `flags2`, so no extended flags (`FUSE_INIT_EXT`) are negotiated; `fuse_entry_out`, `fuse_attr_out`, `fuse_read_in`, `fuse_write_in`, `fuse_create_in` and `fuse_mknod_in` have their full modern sizes, which have not changed since 7.12. 7.31 is old enough that every current libfuse, go-fuse and bazil release supports it and new enough for `BATCH_FORGET` (7.16), `RENAME2` (7.23) and `FUSE_MAX_PAGES` (7.28). gVisor's user-space FUSE uses the same version.

Offered flags: `FUSE_ASYNC_READ`, `FUSE_ATOMIC_O_TRUNC`, `FUSE_BIG_WRITES`, `FUSE_PARALLEL_DIROPS`, `FUSE_MAX_PAGES`. Everything else is left off: there is no page cache (so no writeback cache, `AUTO_INVAL_DATA` or splice), no lock forwarding, no `READDIRPLUS`, no `DONT_MASK` (the kernel applies the umask, as Linux does without that flag). The reply's `max_write` is clamped to 4 KiB..`max_pages` × 4 KiB (at most 1 MiB); reads are split at `max_pages` × 4 KiB and at `max_read=` when given. A failed INIT, or a major version other than 7, makes every request fail with `ECONNREFUSED`.

### Request lifecycle

1. A VFS operation builds a request (header plus arguments in one buffer; the reply buffer is owned by the request), waits for INIT, waits for queue space and appends it to the pending list.
2. A daemon thread's `read(2)` takes the first pending request, copies it and moves it to the processing list. Interrupts are delivered before anything else; forgets are interleaved with requests (up to 16 forget messages per burst, as in Linux).
3. The daemon's `write(2)` finds the request by `unique`, copies the payload, runs the request's end handler and wakes the waiter.

Signals:

- A signal that arrives while the request is still pending withdraws it and the call fails with `EINTR`; the daemon never sees it.
- A signal that arrives after the daemon read it queues `FUSE_INTERRUPT` (unless the daemon answered an earlier interrupt with `ENOSYS`) and the caller keeps waiting for the reply, which is usually `EINTR`. An interrupt answered with `EAGAIN` is queued again.
- A fatal signal (`SIGKILL`, group exit) never leaves a thread stuck: a pending request is withdrawn; a request already read is handed to the connection with `FUSE_INTERRUPT` queued, and its eventual reply is consumed by the kernel. Linux waits uninterruptibly in this case; here the process can always be killed. A reply that created something in the daemon is then undone: `FORGET` for a returned node, `RELEASE` for a returned file handle.

Lookup counts and forgets: every entry reply (`LOOKUP`, `CREATE`, `MKNOD`, `MKDIR`, `SYMLINK`, `LINK`) increments the node's lookup count in both the daemon and the kernel. A node stays cached while a directory entry, an open file or an in-flight operation refers to it; when the last reference goes, the kernel queues `FORGET(nodeid, nlookup)` and drops the node. Queued forgets go out as `BATCH_FORGET` when more than one is waiting. The root (node 1) is never forgotten. On unmount nothing is forgotten: the connection is aborted and the daemon discards its whole table, as with Linux.

Timeouts: entry and attribute validity come from each reply (`entry_valid`, `attr_valid`). A positive cache hit skips `LOOKUP`; a negative reply (node id 0 with a non-zero entry timeout) is cached as a negative entry; an `ENOENT` error is not cached. The kernel itself has no request timeout by default; setting `ISH_FUSE_REQUEST_TIMEOUT=<seconds>` in the host environment aborts a connection whose request (or INIT) takes longer, as Linux 6.14's request timeout does.

Abort and daemon death: closing the last descriptor bound to a connection (daemon exit or crash), unmounting, or a request timeout aborts the connection: queued and in-flight requests fail with `ECONNABORTED`, later operations with `ENOTCONN` ("Transport endpoint is not connected"), and the mount stays until it is unmounted. No `FUSE_DESTROY` is sent at unmount, which matches Linux for non-block (`fuse`, not `fuseblk`) mounts; libfuse runs its destroy callback itself when its read returns `ENODEV`.

Back-pressure: at most 256 synchronous requests wait unread; further requesters block (interruptibly) until the daemon reads. Background requests (`RELEASE`, asynchronous `FLUSH`) and forgets are not bounded because their producers cannot block.

### Operations

| Order | Operations | Notes |
|---|---|---|
| 1 | `INIT`, abort, unmount, daemon death | Connection lifetime |
| 2 | `LOOKUP`, `FORGET`, `BATCH_FORGET`, `GETATTR`, `OPEN`, `RELEASE`, `READ`, `OPENDIR`, `READDIR`, `RELEASEDIR`, `READLINK`, `STATFS` | Read-only use |
| 3 | `CREATE` (with `MKNOD` + `OPEN` fallback on `ENOSYS`), `MKNOD`, `MKDIR`, `WRITE`, `SETATTR` (size, mode, owner, times including `UTIME_NOW`/`UTIME_OMIT`, with `FATTR_FH` from a descriptor), `UNLINK`, `RMDIR`, `RENAME`, `SYMLINK`, `LINK`, `FLUSH`, `FSYNC`, `FSYNCDIR` | Read-write use |
| 4 | `INTERRUPT`, notifications `INVAL_INODE`, `INVAL_ENTRY`, `DELETE`, `POLL` (accepted) | Robustness |

Not sent: `ACCESS`, `GETXATTR` and the other extended-attribute requests, `GETLK`/`SETLK`/`SETLKW`, `FLOCK`-type locks, `FALLOCATE`, `LSEEK`, `READDIRPLUS`, `RENAME2` with flags, `IOCTL`, `POLL`, `COPY_FILE_RANGE`, `BMAP`, `TMPFILE`, `STATX`, `SETUPMAPPING`. The reasons follow from the VFS:

- `access(2)` and permission checks are evaluated by the generic VFS from the file's attributes, which is what `default_permissions` asks for. There is no VFS hook that would forward `access(2)`, so a daemon's `access` handler is not consulted.
- `fallocate(2)` is implemented generically by extending the file with `SETATTR` size.
- `flock(2)` locks are kept in this kernel, per node; `fcntl` record locks use the generic inode lock table. Both work between guest processes, as Linux does when the daemon does not implement lock requests.
- `SEEK_DATA`/`SEEK_HOLE` treat files as having no holes.
- The VFS has no extended-attribute operations.

### Paths, nodes and the VFS

The VFS calls the filesystem with mount-relative paths that it has already normalised (symlinks in intermediate components resolved through `readlink`). `fs/fuse.c` resolves a path component by component from the root node through the entry cache, sending `LOOKUP` for a missing or expired entry. A node's file type never changes for a node id, so the per-component `readlink` probes of the path walk are answered from the cached type without a request. Directory streams keep the last `READDIR` reply and follow the daemon's `off` cookies; `telldir`/`seekdir` and the getdents step-back over an entry that did not fit are served from that buffer.

`st_dev` is a per-connection anonymous device number (`0:256+N`), so each mount has its own device; `st_ino` is the daemon's `attr.ino`.

### Blocking model and lock order

A guest thread performing an operation on a FUSE mount holds no kernel lock while it waits for the daemon: the VFS keeps a reference on the mount (taken and released under `mounts_lock`, which is not held during the call) and the request wait releases the connection lock. The daemon is another guest thread, usually in another guest process, whose `read(2)`/`write(2)` on `/dev/fuse` take only the connection lock. Lock order, outermost first:

```text
mounts_lock -> fd table lock (trylock only, at mount time) -> fuse_conn.lock
fd table lock / mem->lock (write)                         -> fuse_conn.lock
poll->lock                                                -> fuse_conn.lock
fuse_conn.lock -> task sighand->lock, task waiting_cond_lock   (inside wait_for)
```

No path takes `mounts_lock`, an inode lock, a descriptor lock or a memory lock while holding `fuse_conn.lock`; `poll_wakeup` is called only after it is released. Three VFS paths call into the filesystem with a lock held, and each is handled:

- **close.** `close(2)` and process exit drop the last file reference while holding the descriptor-table lock (and `munmap` while holding the address-space lock). A synchronous `FLUSH` would make every thread that needs that table wait for the daemon, and deadlock if the closer is the daemon itself. The kernel records which thread groups and address spaces have read from each connection; a close from one of those, from an exiting task, or after a signal sends `FLUSH` and then `RELEASE` without waiting. Other closers wait for `FLUSH`, so `close(2)` reports the daemon's error, as on Linux. `RELEASE` always follows `FLUSH`, and `FORGET` for the node follows the `RELEASE` reply.
- **mount.** `fs->mount` runs under `mounts_lock`, while a thread closing a file holds its table lock and then takes `mounts_lock`. The mount hook therefore only tries the table lock (retrying for up to 100 ms, then `EBUSY`).
- **mmap and exec.** `mmap(2)` and `execve(2)` call the file's map operation with the address space locked for writing. A daemon thread that shares that address space cannot run guest code without that lock, so the FUSE map operation releases it while it reads the file and checks afterwards that the target range was not mapped in between.

When the daemon itself touches its own mount from its only serving thread, it waits for itself, as on Linux; no kernel lock is involved, so other processes are unaffected and the daemon can be killed. A multi-threaded daemon (libfuse's default) can use its own mount from one thread while others serve.

Deadlock argument: a cycle would need a thread that holds a kernel lock while waiting for the daemon, and a daemon thread that needs that lock to make progress. The only waits for the daemon are `fuse_send_wait` (connection lock released while waiting), the INIT and queue-space waits (same) and the flock wait (same). Of the locks that callers can hold at that point, the descriptor-table and address-space locks are never held by a closer whose wait the daemon must satisfy (asynchronous close for daemon contexts, unlocked I/O in mmap), `mounts_lock` is never held across a wait (the mount hook does not wait), and a descriptor's own lock (held by `read`/`write` for the file offset and by `lseek`) belongs to a FUSE file that the daemon does not use.

### Memory mapping and execution

There is no page cache. A private mapping (`MAP_PRIVATE`, including every `PT_LOAD` segment of an executable) is filled with `READ` requests when it is created; writes to it stay private, as they should. A read-only shared mapping is accepted and holds a snapshot of the file at `mmap` time; later changes to the file are not visible through it. A writable shared mapping fails with `ENODEV`, because there is nothing that could write the pages back. Executing binaries, loading shared libraries and `mmap`-reading files (as `git`, `sha256sum` and compilers do) therefore work; programs that need writable shared file mappings (SQLite's WAL index, LMDB) do not work on a FUSE mount.
