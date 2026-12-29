# FUSE

Termios implements the kernel side of FUSE (Filesystem in Userspace) inside its user-space Linux kernel. An unmodified guest daemon such as `sshfs`, `rclone mount`, or a libfuse example opens `/dev/fuse`, mounts a `fuse` filesystem, and serves requests; every guest process then sees an ordinary mounted directory. No host support, root on the phone, or kernel extension is involved: the device, the request queue, and the filesystem type are all part of the emulated kernel.

| Path | Role |
|---|---|
| `fs/fuse_kernel.h` | Protocol definitions: the Linux 7.3.3 UAPI header `include/uapi/linux/fuse.h` (protocol 7.46), used under its BSD-2-Clause licence |
| `fs/fuse.h` | Connection and request structures, lock order |
| `fs/fuse_dev.c` | `/dev/fuse` (character device 10:229): request queue, read and write, INIT, interrupts, forgets, abort |
| `fs/fuse.c` | The `fuse` filesystem type: path-based VFS operations translated into FUSE requests, node and entry cache |
| `tests/arm64/fuse/` | Raw-protocol test daemon and client, acceptance stages for libfuse, sshfs, git, and rclone |
| `.github/workflows/fuse-tests.yml` | Runs the stages on `ubuntu-24.04-arm`, natively and in the guest |

The app (`app/AppDelegate.m`) and the command-line runtime (`xX_main_Xx.h`) create `/dev/fuse` at start-up as character device 10:229 with mode 0666, as on Linux. Opening the device gives nothing by itself: only root can mount a FUSE file system.

## Mounting a folder from another computer

`sshfs` mounts a folder of any computer that accepts SSH logins: Linux, macOS with Remote Login turned on, or Windows with its OpenSSH server. The phone connects out; the other computer needs nothing besides its SSH server.

```sh
apk add sshfs                     # brings fuse3 (fusermount3) and openssh-client
mkdir -p /mnt/laptop
sshfs -o reconnect,ServerAliveInterval=15,ServerAliveCountMax=3 \
    user@laptop.local:/home/user/project /mnt/laptop
ls /mnt/laptop
grep fuse /proc/mounts            # the mount, with sshfs's source
umount /mnt/laptop                # or: fusermount3 -u /mnt/laptop
```

`sshfs` returns once the folder is mounted and keeps serving it in the background. Because it starts `ssh`, your `~/.ssh/config`, keys, and agent apply as for any `ssh` command. A password or passphrase prompt appears in the terminal before `sshfs` returns. Add `-f` to keep it in the foreground and `-o sshfs_debug,debug` to see every request. The mount is seen by guest programs only, not by the Files app.

### When the app is suspended or the network drops

- iOS suspends the app a few seconds after it leaves the foreground ([Background work](BACKGROUND.md)). `sshfs`, `ssh`, and every program using the mount stop together and continue when the app is opened again; nothing on the mount is lost by the pause. With `termios keepalive on` the app keeps running and the mount stays usable in the background.
- During a longer pause the other computer, a router, or iOS may close the TCP connection. After the app resumes, `ssh` notices a dead connection within `ServerAliveInterval` × `ServerAliveCountMax` seconds (45 s with the options above); until then operations on the mount wait. A waiting program can be stopped with Ctrl-C.
- With `-o reconnect`, `sshfs` then opens a new connection, and the mount keeps working. Files that were open across the drop report I/O errors (`EIO`) and have to be opened again.
- Without `reconnect`, `sshfs` exits when `ssh` does. Every operation on the mount then fails with "Transport endpoint is not connected" (`ENOTCONN`) until `umount /mnt/laptop`; mount it again afterwards.
- A server that stops answering without closing the connection makes operations on the mount wait. In that case, `kill` the `sshfs` process: waiting operations fail, and `umount` removes the mount. Other mounts and programs that do not use this mount are not held up.
- When iOS ends the app, every guest process ends with it, and FUSE mounts are not restored at the next start: the mount point is an empty directory again.

### Limits in practice

- No page cache: every read and write goes through `sshfs` and `ssh` under the interpreter. Expect tens of megabytes per second on a fast network (about 20 MB/s on a GitHub arm64 runner against a local server) and about a millisecond for each uncached operation. `ls -l` of a large directory is fast; opening many small files is not.
- Programs that need a writable shared memory mapping of a file, such as SQLite in WAL mode and LMDB, fail on a FUSE mount. Keep such databases on the guest file system.
- git works on an `sshfs` mount; see [sshfs](#sshfs) below for `safe.directory` and `clone --no-hardlinks`.
- Only root mounts with `mount(2)`; other guest users mount through `fusermount3`, which `sshfs` runs by itself.

## Design

### Wire protocol

Every request is one `read(2)` from `/dev/fuse`: a 40-byte `fuse_in_header` (`len`, `opcode`, `unique`, `nodeid`, `uid`, `gid`, `pid`) followed by opcode-specific arguments. Every reply is one `write(2)` or `writev(2)`: a 16-byte `fuse_out_header` (`len`, `error`, `unique`) followed by the reply arguments when `error` is zero. `error` is a negative Linux errno. A reply whose `unique` is zero is a notification from the daemon (`error` carries the notification code).

`unique` values are even and increase by two. A reply with bit 0 set answers an `FUSE_INTERRUPT` request for the request with the same id minus that bit (as in Linux `fs/fuse/dev.c`).

The device enforces the Linux rules that daemons depend on:

- a read buffer smaller than `FUSE_MIN_READ_BUFFER` (8192 bytes) fails with `EINVAL`; a request larger than the buffer fails its waiter with `EIO` (`E2BIG` for `SETXATTR`);
- a write whose header length differs from the write size fails with `EINVAL`; an unknown `unique` fails with `ENOENT` (libfuse ignores this error, which means that the request was interrupted and withdrawn);
- an error reply that carries a payload, or a fixed-size reply of the wrong size, fails the write with `EINVAL` and the request with `EIO`;
- after the connection is aborted, reads fail with `ENODEV` (libfuse treats this as unmount and leaves its loop), writes fail with `ENOENT`, and `poll(2)` reports `POLLERR` (libfuse uses that at unmount time).

### Mount handshake

libfuse 3 (`lib/mount.c`, `fuse_mount_sys`) opens `/dev/fuse` with `O_RDWR | O_CLOEXEC` and calls

```text
mount(fsname, mountpoint, "fuse.<subtype>", MS_NOSUID | MS_NODEV,
      "fd=N,rootmode=40000,user_id=U,group_id=G[,default_permissions][,allow_other][,max_read=M]")
```

If that `mount(2)` fails with `EPERM`, libfuse falls back to the setuid helper `fusermount3`, which mounts the same way and passes the descriptor back over a Unix socket with `SCM_RIGHTS` (`_FUSE_COMMFD`). Go programs that use the bazil/anacrolix FUSE packages, `rclone mount` among them, always go through `fusermount3`.

As on Linux, `mount(2)` of a `fuse` file system needs root (an effective user id of 0); anyone else gets `EPERM`. For `root` the direct `mount(2)` succeeds. For other users libfuse runs `fusermount3`, which Alpine's `fuse3` package installs setuid root; this kernel honours the setuid bit and supports `SCM_RIGHTS` on Unix sockets, so that path works too.

`sys_mount` accepts `fuse.<subtype>` as `fuse` (the subtype is not recorded, so `/proc/mounts` shows `fuse`). The `fuse` filesystem's mount hook parses the options (Linux requires `fd`, `rootmode`, `user_id`, and `group_id`; unknown options fail with `EINVAL`), looks up the descriptor in the caller's table, checks that it is an unbound `/dev/fuse`, binds it to a new connection, and queues `FUSE_INIT`. The hook does not wait: as in Linux, requests made before the INIT reply wait for it.

libfuse does not touch `/etc/mtab` unless `/run/mount/utab` exists, so nothing else runs at mount time. At unmount, libfuse closes its descriptor, then calls `umount2(mountpoint, MNT_DETACH)` (root) or `fusermount3 -u`.

### INIT negotiation

The kernel advertises protocol **7.31** (Linux 5.4). libfuse 3.18 replies with its own minor (7.45), and both sides use the lower one, which fixes every structure at its 7.31 size. `fuse_init_in` is the 16-byte form without `flags2`, so no extended flags (`FUSE_INIT_EXT`) are negotiated; `fuse_entry_out`, `fuse_attr_out`, `fuse_read_in`, `fuse_write_in`, `fuse_create_in`, and `fuse_mknod_in` have their full modern sizes, which have not changed since 7.12. Version 7.31 is old enough that every current libfuse, go-fuse, and bazil release supports it, and new enough for `BATCH_FORGET` (7.16), `RENAME2` (7.23), and `FUSE_MAX_PAGES` (7.28). gVisor's user-space FUSE uses the same version.

The kernel offers the flags `FUSE_ASYNC_READ`, `FUSE_ATOMIC_O_TRUNC`, `FUSE_BIG_WRITES`, `FUSE_PARALLEL_DIROPS`, and `FUSE_MAX_PAGES`. Everything else is left off: there is no page cache (so no writeback cache, `AUTO_INVAL_DATA`, or splice), no lock forwarding, no `READDIRPLUS`, and no `DONT_MASK` (the kernel applies the umask, as Linux does without that flag).

`max_pages` is capped at 255, not Linux's 256: `read(2)` and `write(2)` pass through a host buffer of at most 1 MiB (`RW_CHUNK_` in `kernel/fs.c`), and a `WRITE` request or a `READ` reply, header included, must fit in one call. The reply's `max_write` is clamped to 4 KiB..`max_pages` × 4 KiB (at most 1020 KiB); reads are split at `max_pages` × 4 KiB and at `max_read=` when given. A failed INIT, or a major version other than 7, makes every request fail with `ECONNREFUSED`.

### Request lifecycle

1. A VFS operation builds a request (header plus arguments in one buffer; the reply buffer is owned by the request), waits for INIT, waits for queue space, and appends the request to the pending list.
2. A daemon thread's `read(2)` takes the first pending request, copies it, and moves it to the processing list. Interrupts are delivered before anything else; forgets are interleaved with requests (up to 16 forget messages per burst, as in Linux).
3. The daemon's `write(2)` finds the request by `unique`, copies the payload, runs the request's end handler, and wakes the waiter.

Signals:

- A signal that arrives while the request is still pending withdraws the request, and the call fails with `EINTR`; the daemon never sees the request.
- A signal that arrives after the daemon read the request queues `FUSE_INTERRUPT` (unless the daemon answered an earlier interrupt with `ENOSYS`), and the caller keeps waiting for the reply, which is usually `EINTR`. An interrupt answered with `EAGAIN` is queued again.
- A fatal signal (`SIGKILL`, group exit) never leaves a thread stuck: a pending request is withdrawn; a request already read is handed to the connection with `FUSE_INTERRUPT` queued, and its eventual reply is consumed by the kernel. Linux waits uninterruptibly in this case; here the process can always be killed. A reply that created something in the daemon is then undone: `FORGET` for a returned node, `RELEASE` for a returned file handle.

Lookup counts and forgets: every entry reply (`LOOKUP`, `CREATE`, `MKNOD`, `MKDIR`, `SYMLINK`, `LINK`) increments the node's lookup count in both the daemon and the kernel. A node stays cached while a directory entry, an open file, or an in-flight operation refers to it; when the last reference goes, the kernel queues `FORGET(nodeid, nlookup)` and drops the node. Queued forgets go out as `BATCH_FORGET` when more than one is waiting. The root (node 1) is never forgotten. On unmount nothing is forgotten: the connection is aborted and the daemon discards its whole table, as with Linux.

Timeouts: entry and attribute validity come from each reply (`entry_valid`, `attr_valid`). A positive cache hit skips `LOOKUP`; a negative reply (node id 0 with a non-zero entry timeout) is cached as a negative entry; an `ENOENT` error is not cached. The kernel itself has no request timeout by default; setting `ISH_FUSE_REQUEST_TIMEOUT=<seconds>` in the host environment aborts a connection whose request (or INIT) takes longer, as Linux 6.14's request timeout does.

Abort and daemon death: closing the last descriptor bound to a connection (daemon exit or crash), unmounting, or a request timeout aborts the connection. Queued and in-flight requests then fail with `ECONNABORTED` and later operations with `ENOTCONN` ("Transport endpoint is not connected"), and the mount stays until it is unmounted. No `FUSE_DESTROY` is sent at unmount, which matches Linux for non-block (`fuse`, not `fuseblk`) mounts; libfuse runs its destroy callback itself when its read returns `ENODEV`.

Back-pressure: at most 256 synchronous requests wait unread; further requesters block (interruptibly) until the daemon reads. Background requests (`RELEASE`, asynchronous `FLUSH`) and forgets are not bounded because their producers cannot block; there is at most one of each per open file or cached node.

Memory: the protocol, not the daemon, bounds every buffer that the kernel side holds. A request and its reply buffer (at most `max_pages` × 4 KiB) belong to the thread waiting for them, a directory stream keeps one `READDIR` reply of at most 32 KiB, and the entry cache holds at most 8192 names. A reply larger than its request allows fails with `EINVAL`. Mapped files are the exception: see [Memory mapping and execution](#memory-mapping-and-execution).

### Operations

| Order | Operations | Notes |
|---|---|---|
| 1 | `INIT`, abort, unmount, daemon death | Connection lifetime |
| 2 | `LOOKUP`, `FORGET`, `BATCH_FORGET`, `GETATTR`, `OPEN`, `RELEASE`, `READ`, `OPENDIR`, `READDIR`, `RELEASEDIR`, `READLINK`, `STATFS` | Read-only use |
| 3 | `CREATE` (with `MKNOD` + `OPEN` fallback on `ENOSYS`), `MKNOD`, `MKDIR`, `WRITE`, `SETATTR` (size, mode, owner, times including `UTIME_NOW`/`UTIME_OMIT`, with `FATTR_FH` from a descriptor), `UNLINK`, `RMDIR`, `RENAME`, `SYMLINK`, `LINK`, `FLUSH`, `FSYNC`, `FSYNCDIR` | Read-write use |
| 4 | `GETXATTR`, `SETXATTR`, `LISTXATTR`, `REMOVEXATTR` | Extended attributes |
| 5 | `INTERRUPT`, notifications `INVAL_INODE`, `INVAL_ENTRY`, `DELETE`, `POLL` (accepted) | Robustness |

Not sent: `ACCESS`, `GETLK`/`SETLK`/`SETLKW`, `FLOCK`-type locks, `FALLOCATE`, `LSEEK`, `READDIRPLUS`, `RENAME2` with flags, `IOCTL`, `POLL`, `COPY_FILE_RANGE`, `BMAP`, `TMPFILE`, `STATX`, `SETUPMAPPING`. The reasons follow from the VFS:

- `access(2)` and permission checks are evaluated by the generic VFS from the file's attributes, which is what `default_permissions` asks for. There is no VFS hook that would forward `access(2)`, so a daemon's `access` handler is not consulted.
- `fallocate(2)` is implemented generically by extending the file with `SETATTR` size.
- `flock(2)` locks are kept in this kernel, per node; `fcntl` record locks use the generic inode lock table. Both work between guest processes, as Linux does when the daemon does not implement lock requests.
- `SEEK_DATA`/`SEEK_HOLE` treat files as having no holes.

Extended attributes go to the daemon under every name except `security.capability`, which cannot be set, and those of access control lists. `SETXATTR` has the short header (`FUSE_SETXATTR_EXT` is not offered). A daemon that answers a request with `ENOSYS` is not sent it again, and the call fails with `ENOTSUP`, as on Linux.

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

No path takes `mounts_lock`, an inode lock, a descriptor lock, or a memory lock while holding `fuse_conn.lock`; `poll_wakeup` is called only after that lock is released. Three VFS paths call into the filesystem with a lock held, and each is handled:

- **close.** `close(2)` and process exit drop the last file reference while holding the descriptor-table lock (and `munmap` while holding the address-space lock). A synchronous `FLUSH` would make every thread that needs that table wait for the daemon, and it would deadlock if the closer is the daemon itself. The kernel records which thread groups and address spaces have read from each connection; a close from one of those, from an exiting task, or after a signal sends `FLUSH` and then `RELEASE` without waiting. Other closers wait for `FLUSH`, so `close(2)` reports the daemon's error, as on Linux. `RELEASE` always follows `FLUSH`, and `FORGET` for the node follows the `RELEASE` reply.
- **mount.** `fs->mount` runs under `mounts_lock`, while a thread closing a file holds its table lock and then takes `mounts_lock`. The mount hook therefore only tries the table lock (retrying for up to 100 ms, then `EBUSY`).
- **mmap and exec.** `mmap(2)` and `execve(2)` call the file's map operation with the address space locked for writing. A daemon thread that shares that address space cannot run guest code without that lock, so the FUSE map operation releases the lock while it reads the file and checks afterwards that the target range was not mapped in between.

When the daemon itself touches its own mount from its only serving thread, it waits for itself, as on Linux; no kernel lock is involved, so other processes are unaffected and the daemon can be killed. A multi-threaded daemon (libfuse's default) can use its own mount from one thread while others serve.

Deadlock argument: a cycle would need a thread that holds a kernel lock while waiting for the daemon, and a daemon thread that needs that lock to make progress. The only waits for the daemon are `fuse_send_wait` (connection lock released while waiting), the INIT and queue-space waits (same), and the flock wait (same). None of the locks that callers can hold at that point closes such a cycle. The descriptor-table and address-space locks are never held by a closer whose wait the daemon must satisfy (asynchronous close for daemon contexts, unlocked I/O in mmap). `mounts_lock` is never held across a wait (the mount hook does not wait). A descriptor's own lock (held by `read`/`write` for the file offset and by `lseek`) belongs to a FUSE file that the daemon does not use.

### Memory mapping and execution

There is no page cache. A private mapping (`MAP_PRIVATE`, including every `PT_LOAD` segment of an executable) is filled with `READ` requests when it is created; writes to it stay private, as they should. A read-only shared mapping is accepted and holds a snapshot of the file at `mmap` time; later changes to the file are not visible through it. A writable shared mapping fails with `ENODEV`, because there is nothing that could write the pages back. Executing binaries, loading shared libraries, and `mmap`-reading files (as `git`, `sha256sum`, and compilers do) therefore work; programs that need writable shared file mappings (SQLite's WAL index, LMDB) do not work on a FUSE mount.

The mapping's host memory is anonymous and filled when the mapping is made, up to the end of the file. Its pages are charged to the guest memory cap as those of a private file mapping are ([Memory admission](MEMORY_ADMISSION.md#when-anonymous-pages-are-charged)): when the guest first writes one (`P_PRIVATE_COPY`), not when the daemon's data is read in.

## Using FUSE in the guest

The app and the command-line runtime create `/dev/fuse` (character device 10:229, mode 0666) at start-up together with the other device nodes. In a root filesystem used by an older build that lacks it, create it by hand:

```sh
mknod -m 666 /dev/fuse c 10 229
```

### sshfs

```sh
apk add sshfs
mkdir -p /mnt/laptop
sshfs -o reconnect,ServerAliveInterval=15 user@laptop:/home/user/project /mnt/laptop
ls /mnt/laptop
fusermount3 -u /mnt/laptop        # or: umount /mnt/laptop
```

`sshfs` starts `ssh`, so the usual `~/.ssh/config`, keys, and agent apply. Add `-f` to keep `sshfs` in the foreground and `-o sshfs_debug,debug` to see the requests.

git on sshfs: a repository on the mount belongs to the remote account, so git run as root asks for `git config --global --add safe.directory <path>` first. `git clone` from a local path on sshfs to the same mount fails with `hardlink different from source`, on Linux as well: sshfs gives each path its own inode number, and git checks that a hard link has the source's. Use `git clone --no-hardlinks` or a `file://` URL.

### libfuse filesystems

`apk add fuse3` provides `fusermount3` and the library; `fuse3-dev` has the headers for building filesystems with the guest compiler. Programs built on libfuse 3 mount with `mount(2)` directly when they run as root, and through `fusermount3` otherwise.

### rclone

`rclone mount` mounts through `fusermount3`, which passes the descriptor back over a Unix socket. rclone reads `/proc/self/mountinfo` before and after mounting; that file lists a FUSE mount from the kernel's own records without a request to the daemon, so a daemon that stops answering does not hold up readers of it.

```sh
apk add rclone fuse3
rclone mount remote:path /mnt/remote &   # a remote set up with rclone config
fusermount3 -u /mnt/remote
```

## Status

| Area | State |
|---|---|
| Device, INIT, mount, unmount, daemon death, request timeout | Works; covered by `tests/arm64/fuse/fusetest.c` natively and in the guest |
| Read-only operations | Works |
| Read-write operations | Works |
| Interrupts, fatal signals, forgets, several mounts, threaded daemons, `poll(2)` on `/dev/fuse` | Works |
| Private and read-only shared `mmap`, executing binaries from a mount | Works |
| Writable shared `mmap` | Refused with `ENODEV` |
| `access(2)` forwarding, lock forwarding, `READDIRPLUS`, writeback cache, splice | Not implemented (see Operations) |
| libfuse 3.18.3 `hello`, `hello_ll`, `passthrough` | Work (built with the guest's gcc) |
| libfuse 3.18.3 `passthrough_ll` | Works: its `fstatat(fd, "", AT_EMPTY_PATH \| AT_SYMLINK_NOFOLLOW)` on `O_PATH` descriptors is answered from the descriptor |
| git on sshfs | Works: clone (`--no-hardlinks`), build with `make`, run the built binary, commit, push to a bare repository |
| rclone 1.75 | Works with the local backend: mount through `fusermount3`, list, read, write, unmount |
| `/proc/self/mountinfo` with a stopped daemon | Lists the mount without waiting |
| sshfs 3.7 | Works: mount, list, read, write, rename, symlinks, chmod, times, 8 MiB copy with checksum, concurrent access, unmount |

`.github/workflows/fuse-tests.yml` records the full acceptance table, with timings, in each run's summary.

## Performance

Measured on a GitHub `ubuntu-24.04-arm` runner. "Native" is the same program against the runner's Linux kernel; "guest" runs under the interpreter. The test daemon answers from memory, so its numbers are the cost of the kernel round trip.

| Measurement | Native Linux | Native, `direct_io` | Guest |
|---|---|---|---|
| Test daemon: `fstat` with attribute timeout 0 (one `GETATTR`) | 15 µs | | 18 µs |
| Test daemon: 1-byte `pread` (native: page cache; guest: one `READ`) | 0.3 µs | | 18 µs |
| Test daemon: 4 MiB sequential read | 1490 MB/s | | 885 MB/s |
| Test daemon: 4 MiB sequential write | 1030 MB/s | | 450–570 MB/s |
| Guest fakefs, no FUSE: 1-byte `pread` / `stat` | | | 0.9 µs / 16 µs |
| sshfs: 8 MiB sequential read, 128 KiB reads | 316 MB/s | 228 MB/s | 17 MB/s |
| sshfs: 8 MiB sequential write | 81 MB/s | 80 MB/s | 19.5 MB/s |
| sshfs: 1-byte `pread` | 1.6 µs | 161 µs | 680 µs |
| sshfs: `open` + `close` | 231 µs | 207 µs | 1200 µs |
| sshfs: cached `stat` | 2.1 µs | 2.1 µs | 12 µs |

The kernel round trip is a hand-off between two host threads and costs about as much as a Linux FUSE round trip; the daemon's own code runs under the interpreter. "Native, `direct_io`" mounts sshfs on the runner with `-o direct_io`, which bypasses the Linux page cache, as this kernel always does. The remaining gap (4 to 13 times for sshfs) is `ssh` and the SFTP client running under the interpreter, encryption included. Expect sshfs in the guest to move tens of megabytes per second on the runner's cores, and less on a phone, and every uncached operation to cost about a millisecond.

## Security

- A FUSE daemon is an ordinary guest program with the guest's privileges. The kernel trusts its replies only as far as their format: sizes are checked, names in directory listings may not contain `/`, a node id cannot be reused as the root, and file types do not change under a cached node.
- A mount is visible to every guest process, as on Linux. Without `allow_other`, only processes whose real, effective, and saved user and group ids equal the mounting user's (`user_id=`, `group_id=`) may use it, and this applies to root too. When everything runs as root and mounts with `user_id=0`, `allow_other` changes nothing; the option matters once processes run as other users.
- `default_permissions` is in effect for every mount: permission checks use the file's mode bits from the daemon, and root bypasses them.
- Mounting needs root, as on Linux; other users mount through the setuid `fusermount3`. A mount whose `user_id` is not 0 is always `nosuid` and `nodev`, also after a remount.
- A daemon can make callers wait indefinitely. Callers can always be killed; killing the daemon fails every waiting call with `ECONNABORTED` and later ones with `ENOTCONN`, after which `umount` removes the mount. `ISH_FUSE_REQUEST_TIMEOUT` bounds the wait for unattended runs of the command-line runtime.
- Data passes through host memory of the app; nothing leaves the guest except what the daemon itself sends (for example over `ssh`).

## Limits

- No page cache: every `read` and `write` reaches the daemon, in pieces of at most `max_pages` × 4 KiB (1020 KiB with libfuse 3).
- `getcwd(2)` and `/proc/<pid>/fd` show the path a file or directory was opened with; a later rename of a parent is not reflected.
- `close(2)` sends `FLUSH` and `RELEASE` without waiting when the closing process has itself read from `/dev/fuse` (it might be the daemon); its `close` then does not report the daemon's flush result.
- `FUSE_DESTROY` is not sent; `fuseblk` mounts are not supported.
- 256 unread synchronous requests per connection; up to 8192 cached directory entries per mount before the oldest are forgotten.
- `/proc/mounts` lists FUSE mounts as type `fuse` without the subtype.
- A reply may be written to any descriptor of the connection. Linux keeps a separate processing queue per cloned descriptor (`FUSE_DEV_IOC_CLONE`) and rejects a reply on another one with `ENOENT`; daemons written for Linux already reply on the descriptor they read from.
