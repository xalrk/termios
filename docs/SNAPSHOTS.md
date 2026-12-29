# Snapshots

`termios snapshot` keeps cheap, deduplicated snapshots of chosen directory trees in the guest, so that a bad run of an unattended program can be rolled back. It runs inside the guest (the Linux system in the app) and needs nothing from the app. The end of this page specifies a [host-level snapshot](#host-level-snapshots-of-the-whole-root) of the whole root filesystem, which only the app can take and which is not implemented.

## Install

The command is one Python 3 file using only the standard library. Git mode also needs `git`.

```sh
apk add python3            # and git, for git mode
install -m 755 tools/snapshot/termios-snapshot /usr/local/bin/termios-snapshot
```

### Why Python

A snapshot tool has to handle any file name (spaces, newlines, bytes that are not UTF-8), hash file contents, write files atomically with `fsync`, take a lock that dies with its holder, and keep a structured manifest. In POSIX `sh` with BusyBox, each of those means another process per file, and starting a process is the most expensive thing the interpreter does (see [the measurements](#measurements)). Python does all of this work in one process. The cost is the `python3` package and its start-up time, which is paid once per command. The [session journal](SESSION_JOURNAL.md), which runs at every prompt, is written in `sh` for the opposite reason.

## Quick start

```sh
termios snapshot create                       # snapshot the configured roots, or $HOME
termios snapshot create before-upgrade ~/src/app
termios snapshot list
termios snapshot diff before-upgrade          # what changed since
termios snapshot restore before-upgrade --dry-run
termios snapshot restore before-upgrade ~/src/app/config   # only one path
termios snapshot create --git wip ~/src/app   # git mode, see below
termios snapshot auto -- make deploy          # snapshot if anything changed, then run
```

## Commands

| Command | Effect |
|---|---|
| `create [NAME] [PATH...]` | Snapshots each `PATH` (default: the configured roots, or `$HOME`). `NAME` is letters, digits, `.`, `_`, and `-`, at most 100 characters; the default is the UTC time, `20261130T210405Z`. A first argument that is not a valid name, or contains `/`, is a path: write `./dir` for a relative directory. |
| `list [--json]` | Snapshots, oldest first, with entries, logical size, bytes newly stored, roots, and flags. |
| `show NAME [--files] [--json]` | Details of one snapshot; `--files` lists every entry. |
| `diff NAME [PATH...]` | What changed since the snapshot: `A` added, `D` deleted, `M` content changed, `T` type changed, `m` only mode, owner, or symlink target changed. `--quiet` exits 1 when anything changed. `-z` separates entries with NUL bytes; `--json` prints objects. |
| `restore NAME [PATH...]` | Puts the whole snapshot, or the given paths, back. See [Restore](#restore). |
| `restore --resume` / `--abandon` | Finishes, or forgets, an interrupted restore. |
| `delete NAME...` | Deletes snapshots and the data no other snapshot shares. |
| `prune` | Applies the retention policy. See [Retention](#retention). |
| `auto [-- COMMAND...]` | For unattended use. See [Automation](#automation). |
| `verify [NAME...] [--quick]` | Checks each manifest against its checksum and each object against its hash (`--quick`: only that objects exist). Exits 1 on any problem. |
| `pin NAME` / `unpin NAME` | Protects a snapshot from `prune`. |
| `status [--json]` | Store location and size, a busy lock, leftovers of interrupted operations, an interrupted restore. |
| `gc` | Removes data no snapshot references and leftovers of interrupted operations. |
| `browse NAME DIR` | A read-only view of a snapshot under `DIR`, made of hard links to the stored objects. |

Options of `create`:

| Option | Effect |
|---|---|
| `--git` | Git mode for the repository at `PATH` or the current directory. |
| `--reason TEXT` | Stored with the snapshot and shown by `list`. |
| `--exclude PATTERN` | Leaves out a name at any depth (a pattern without `/`) or a path relative to the root (with `/`). Shell glob syntax. Repeatable. |
| `--no-default-excludes` | Keeps the caches excluded by default. |
| `--gitignore` | Also leaves out what `.gitignore` files ignore, and `.git` directories. |
| `--cross-devices` | Enters other filesystems below a root (bind mounts, `/tmp`). By default they are skipped. |
| `--pin` | Creates the snapshot pinned. |
| `--wait SECONDS` | How long to wait for a busy store (default 30). |

The default excludes are `node_modules`, `target`, `__pycache__`, `.cache`, `.npm`, `.gradle`, `.tox`, `.mypy_cache`, and `.pytest_cache`: directories a build or a package manager recreates.

## Configuration

`~/.config/termios/snapshot.conf` (or `$TERMIOS_SNAPSHOT_CONFIG`) holds `key = value` lines:

```text
root = ~/src/app
root = ~/notes
exclude = *.log
gitignore = yes
keep-last = 10
keep-hourly = 24
keep-daily = 7
keep-weekly = 4
max-size = 2G
auto-keep-last = 20
auto-min-interval = 600
fsync = yes
```

`root` and `exclude` may repeat. `store` sets the store directory, which `TERMIOS_SNAPSHOT_STORE` overrides; the default is `~/.local/state/termios/snapshots`. Every retention key also exists with an `auto-` prefix, used by `auto` in preference to the general one. `fsync = no` (or `TERMIOS_SNAPSHOT_NO_FSYNC=1`) skips `fsync`, which protects against power loss and host crashes but not against the app being killed.

## How it works

### Storage

```text
STORE/
  VERSION              termios-snapshot/1
  lock                 flock(2) lock; holds the holder's process ID
  objects/ab/cdef…     file contents, named by SHA-256, mode 0444
  snapshots/NAME/      one directory per complete snapshot
    info.json          name, time, roots, excludes, reason, counts, checksums
    manifest           JSON lines: one entry per file, directory, link or special file
    pinned             present when pinned
  tmp/                 work directories of creates and deletes in progress
  restore.json         present while a restore is in progress
```

A file's content is stored once however many snapshots and names refer to it. Files up to 4 MiB are one object; larger files are split into 4 MiB chunks, so a change in the middle of a large file stores one new chunk. A chunk of zeros is not stored, and comes back as a hole on a filesystem that supports sparse files.

The manifest records for each entry its path relative to the root, type, mode (including set-user-ID, set-group-ID, and sticky bits), owner, group, modification and access times in nanoseconds, size and object list, symlink target, device numbers, and which names are hard links of the same file. Paths are kept byte for byte: JSON carries bytes that are not UTF-8 as escaped surrogates.

Creating a second snapshot reads only the files that changed. Like `git` and `rsync`, it trusts a file whose size, modification time, change time, and inode number match the previous snapshot of the same tree, and reuses that snapshot's object list. A file modified without changing any of those four is not seen as changed; `diff --checksum` and `restore --checksum` compare contents instead.

### Why not hard-link trees or reflinks

The usual ways to make cheap snapshots do not work, or do not pay off, in the guest:

- filesystem snapshots (btrfs, ZFS) and overlay mounts are not available inside the emulated kernel;
- a reflink (`FICLONE`) fails in the guest (see the [capability table](#guest-filesystem-capabilities));
- a tree of hard links to the live files would alias them: a program that rewrites a file in place would rewrite the snapshot too. Hard links to a previous snapshot's copies (`rsync --link-dest`) are safe, but cost one link, one row in the database of the fakefs (the guest's root filesystem), and a full directory tree per file per snapshot, against one manifest line here. A hard link also shares its mode and times with every other name, so metadata still needs a manifest.

The store therefore copies each new content once into a content-addressed object, and hard links appear only in `browse`, which links the store's read-only objects into a view.

### Atomicity and crash safety

- **Create.** Objects are written to a temporary name, `fsync`ed, and renamed to their hash, so an object that exists is complete. The manifest is written in `tmp/create-NAME.PID/` and flushed as it grows; when everything is written, the directory is renamed to `snapshots/NAME`. That rename is the moment the snapshot appears: before the rename there is no snapshot of that name, and after it the snapshot is complete.

  A create that is killed leaves its work directory and some unreferenced objects. The next create (or `gc`) removes the directory, keeping its partial manifest as a source of hashes, so files hashed before the interruption are not read again, and objects already stored are not written again. `gc` deletes unreferenced objects.
- **Restore.** Before changing anything, a restore takes a safety snapshot (`pre-restore-TIME`) of the paths it is about to replace and writes `restore.json`. Then it deletes what the snapshot does not have, writes each file to a temporary name in the same directory and renames it over the old one, recreates hard links, and finally sets directory modes and times, deepest first. At every moment each file is either its old version or its restored version, never a mixture.

  A restore that is killed leaves `restore.json`. Every other mutating command then refuses to run until `restore --resume` finishes the same restore (repeating steps already done is harmless) or `restore --abandon` forgets it. The safety snapshot stays either way.
- **Delete.** The snapshot directory is renamed into `tmp/` first, so the snapshot disappears at once, and is then removed.
- **Locking.** `create`, `restore`, `delete`, `prune`, `auto`, and `gc` hold an exclusive `flock` on `STORE/lock` for their whole run. The kernel drops the lock when its holder ends, however it ends, so a killed process never leaves a stale lock. `list`, `show`, `diff`, `verify`, and `status` take no lock: published snapshots never change.
- **Integrity.** Every object is named by its SHA-256 and `verify` rehashes it. `info.json` holds the manifest's SHA-256. A restore checks each object's hash before writing, so a damaged object stops the restore before it overwrites anything with bad data.

### Restore

```sh
termios snapshot restore NAME [PATH...] [--dry-run] [--to DIR] [--no-delete] [--no-safety] [--checksum]
```

- Without `PATH`, every root of the snapshot is restored; with paths, only those entries and what lies below them.
- Files that did not exist in the snapshot are deleted, except names the snapshot excluded (so `node_modules` survives a restore). `--no-delete` keeps them.
- `--dry-run` prints `+` (created), `~` (replaced), `m` (metadata only), and `-` (deleted) lines and changes nothing.
- `--to DIR` restores into `DIR/<root path>` and takes no safety snapshot.
- Modes, times, symlinks, hard links, and FIFOs are always restored, ownership when running as root, and device nodes when the guest allows `mknod`. Sockets are recorded but not recreated.
- A file that could not be read when the snapshot was taken (recorded with its error) is left as it is.

### Git mode

```sh
termios snapshot create --git [NAME] [REPOSITORY]
```

Git mode snapshots a repository with git itself, which already stores contents by hash. It copies the repository's index to a temporary file (keeping its stat data, so unchanged files are not hashed again), adds every tracked and untracked, non-ignored file to that copy with `git add -A`, writes the tree, and stores it as a commit under `refs/termios/snapshots/NAME`. Like a `git stash` commit, this commit has the current `HEAD` and a second commit holding the staged index as parents. The user's index, `HEAD`, branches, stash, and working tree are not touched, and no hooks run. Commits are made as `termios-snapshot`, so no git identity is needed.

`diff` compares the snapshot's tree with a tree of the current working tree made the same way. `restore` deletes files added since, writes back the files that differ (through a temporary index and `git checkout-index`), and leaves the index alone unless `--index` is given. `delete` removes the ref; git's own `gc` later removes the objects.

Git mode does not include ignored files, empty directories, file modes other than 644, 755, and symlinks, or the contents of submodules (it records their commit). It is faster than a files snapshot of a large repository because unchanged files cost nothing.

### Retention

`prune` keeps three groups of snapshots and deletes the rest: the newest `keep-last` snapshots, the newest snapshot of each of the last `keep-hourly` hours, `keep-daily` days, and `keep-weekly` ISO weeks that have snapshots, and every pinned snapshot. `--match GLOB` limits `prune` to some names. Then, while the store is larger than `max-size`, it deletes the oldest unpinned snapshot that remains, never the newest. Store size counts each object once, so deleting a snapshot frees only the data no other snapshot shares, and the size budget accounts for that. Defaults: last 10, hourly 24, daily 7, weekly 0, no size limit.

### Automation

```sh
termios snapshot auto [--reason TEXT] [--min-interval SECONDS] [--git] [--no-prune] [-- COMMAND...]
```

`auto` snapshots the configured roots as `auto-TIME`, unless the result is identical to the last `auto-` snapshot of the same roots (then it creates nothing). It then prunes `auto-*` snapshots with the `auto-` settings, and finally runs `COMMAND` and exits with that command's status. If the snapshot fails, `COMMAND` does not run unless `--keep-going` is given. The wait for a busy store is up to 300 seconds.

Before a risky step of an unattended program:

```sh
termios snapshot auto --reason "agent run 42" -- ./run-agent.sh
```

Periodically, from the job daemon (`termios-jobd`), as a scheduled job:

```json
{"format": "termios-job/1", "id": "snapshot-hourly", "argv": ["termios-snapshot", "auto", "--min-interval", "1800"], "schedule": {"every": 3600}}
```

`auto` returns quickly when nothing changed: it only compares sizes and times with the previous manifest.

## Limits

- Snapshots live on the same storage as the files. They protect against programs, not against losing the phone or the app's data container; for that, export the store, or use the [host-level snapshots](#host-level-snapshots-of-the-whole-root) together with an off-device copy.
- Not preserved: extended attributes, ACLs, change times, sockets, and owners when not running as root. Directory sizes and link counts follow from the restored tree.
- A snapshot is a walk of the tree while programs may be writing to it. Each file is read consistently (a file that changes while it is read is read again, up to three times, then recorded with a warning), but files written during the walk can be captured at different moments. Stop the writers, or use git mode, for a snapshot of one instant.
- Manifests are loaded into memory for `diff`, `restore`, and pruning by size: roughly 0.5 KiB per entry.
- `diff` and `restore` trust size and modification time unless `--checksum` is given.

## Measurements

`tools/snapshot/tests/test_snapshot.py` and the shell-cost probe made these measurements. Numbers in the guest are from the GitHub `ubuntu-24.04-arm` runner.

| Measurement | Native (ubuntu-latest, x86-64) | Termios guest (ubuntu-24.04-arm) |
|---|---|---|
| `python3 -c pass` | | 422 ms (271 ms with `-S`) |
| `create`, a tree of 32 entries and 10 MiB with odd names, links, and a sparse file | 0.08 s | 2.9 s |
| `restore` of that tree after changing most of it | 0.12 s | 4.4 s |
| Second snapshot of 44 files, 24.8 MiB, two of them changed | 0.06 s | 3.0 s |
| `create --git`, small repository | 0.07 s | 2.3 s |
| Deduplication, three snapshots of the same tree | 8.46 (74.3 MiB in 8.8 MiB) | 8.46 |
| Sparse 12 MiB file after restore: allocated | 4 KiB | 4 KiB |
| `kill -9` during `create`, rounds that hit a running process | 3 of 4 | 4 of 4 |
| `kill -9` during `restore`, rounds that hit a running process | 4 of 4 | 4 of 4 |

Guest figures were measured in CI on an ARM64 Linux runner, native ones on an x86-64 Linux runner. Most of a guest command's time is the interpreter starting Python (about 0.4 s) and hashing.

## Guest filesystem capabilities

`tools/snapshot/tests/fscaps.py DIR...` probes a filesystem. The table has its results inside the Termios guest (command-line runtime on the GitHub `ubuntu-24.04-arm` runner, Alpine 3.24.2 fakefs, running as root). `/root` and `/tmp` gave the same answers; both are stored in the fakefs.

| Capability | Result | Detail |
|---|---|---|
| Hard links in one directory and across directories | yes | same inode, shared data, `st_nlink` counts correctly |
| Hard link to a symlink | yes | |
| Mode shared between hard links | yes | as on Linux |
| Reflink (`FICLONE` ioctl), `cp --reflink=always` | no | `ENOTTY` |
| `copy_file_range` | yes | copies data; no sharing |
| Sparse files | yes | a 64 MiB file with one written block allocates 4 KiB on the host |
| `SEEK_DATA` / `SEEK_HOLE` | no | `EINVAL` |
| `rename` over an existing file | yes | a concurrent reader saw only the old or the new file in about 430 reads |
| `rename` of a directory over an empty one; refusal over a non-empty one | yes | `ENOTEMPTY` |
| `fsync`, `fdatasync`, `fsync` of a directory | yes | |
| Modification time with nanoseconds | yes | no loss |
| Symlink times (`lutimes`) | yes | |
| `chown` to any IDs, `lchown` | yes | stored in the fakefs database |
| Set-user-ID, set-group-ID, sticky bits | yes | |
| `mkfifo`, `mknod` of a character device, Unix socket files | yes | |
| Names with spaces, newlines, non-UTF-8 bytes, 255 bytes | yes | |
| Extended attributes (`user.*`) | no | `ENOTSUP` |
| `flock` between processes | yes | a second `LOCK_NB` gets `EAGAIN` |
| `O_TMPFILE` | no | `EISDIR` |
| Inode number kept across `rename` | yes | the stat cache relies on it |
| Sequential write, 16 MiB with `fsync` | | 120 to 270 MiB/s on the runner |

### Emulator findings

- `flock` with `LOCK_NB` on a file another process holds used to return `EPERM` instead of `EWOULDBLOCK`; `realfs_flock` in `fs/real.c` now maps the error, and the probe sees `EAGAIN`. `termios snapshot` still accepts `EPERM` as "busy", for older builds.
- `ISH_BIND_MOUNTS` with a host directory that contains the fakefs (for example the repository checkout that holds `alpine-arm64-fakefs`) mounts the directory one level above: `compute_relative_path` in `fs/fake.c` counts one `..` too many when the target is an ancestor of the link's directory. Reproduce: `ISH_BIND_MOUNTS="/mnt/src=$PWD:ro" ./build-arm64-linux/ish -f ./alpine-arm64-fakefs /bin/ls /mnt/src` lists the parent of `$PWD`. The test runner copies the tools to a separate directory instead.
- The session journal's crash-recovery tests made the emulator itself crash (`HOST CRASH: signal 11`, fault address `0x10`): reaping the last process of a session whose leader had been reaped first read the session's freed pid entry (`task_leave_session` in `kernel/group.c`). A dead session leader now also drops the session's controlling terminal, as on Linux. In the guest the crash-recovery tests pass, and the bash one passes 30 times out of 30; the `Overhead` tests measure 6.6 to 9.8 ms per prompt there, above their 5 ms budget.
- `SEEK_DATA`/`SEEK_HOLE`, `O_TMPFILE`, and extended attributes are not implemented; nothing in these tools needs them.

## Host-level snapshots of the whole root

This section specifies a feature for the app, none of which is implemented. It is written so that a developer working in `app/` and the kernel can implement the feature without redesign.

### Why

The guest cannot snapshot its own root filesystem, because it sees the fakefs through the emulated kernel and has no way to clone it. The app can. A fakefs root is a host directory `data/` holding file contents, plus a SQLite database `meta.db` holding Linux metadata (modes, owners, symlink targets, device numbers), keyed by host inode number. On APFS, `clonefile(2)` copies a directory tree in time proportional to the number of entries, sharing all data blocks with the original until either side writes. `FileManager.copyItem` clones on APFS as well.

### Command interface

The interface is a planned subcommand of the `termios` command, `snapshot-root`, carried over the same channel as the other app subcommands. It is not implemented:

```text
snapshot-root create [NAME] [--reason TEXT]
snapshot-root list [--json]
snapshot-root delete NAME
snapshot-root restore NAME        # takes effect at the next launch of the root
snapshot-root status [--json]     # sizes, pending restore, last error
```

Names follow the rules of `termios snapshot`. `create` prints the name and the time the guest was paused; `list` shows name, time, reason, entry count, and the space only that snapshot holds. The command exits non-zero with a message when the app refuses (low space, a quiesce timeout).

### Layout

```text
<app container>/roots/<root>/data/            the live root
<app container>/roots/<root>/meta.db
<app container>/root-snapshots/<root>/<NAME>/data/      clone of data/
<app container>/root-snapshots/<root>/<NAME>/meta.db    consistent copy of meta.db
<app container>/root-snapshots/<root>/<NAME>/info.json  name, time, reason, app version, guest epoch
<app container>/root-snapshots/<root>/.pending-restore   NAME, while a restore waits for the next launch
```

Snapshots sit outside the root, so the guest cannot see or modify them. Each is created under a temporary name and renamed into place when complete, as in `termios snapshot`.

### Quiescing

A clone is consistent only if nothing writes to `data/` or `meta.db` while it is taken. "Quiesced" means all of the following hold:

1. No guest thread is inside a file-system call that changes state: `write`, `pwrite`, `writev`, `truncate`, `fallocate`, `rename`, `link`, `unlink`, `mkdir`, `rmdir`, `symlink`, `mknod`, `chmod`, `chown`, `utimensat`, `setxattr`, the opening of a file with `O_CREAT` or `O_TRUNC`, and `close` of a file being written.
2. No fakefs SQLite transaction is open, and the write-ahead log has been checkpointed.
3. Shared file mappings (`MAP_SHARED` of fakefs files) have been written back with `msync`, and no guest thread can store into them until the clone finishes.
4. No native-offload handler is writing into the root on the guest's behalf.

The proposed mechanism stops guest threads, not only file-system calls, because of point 3:

- Add a global "pause requested" flag and a counter of running guest threads to the kernel. Each guest thread checks the flag where it already checks for pending signals (on syscall entry and exit, and at the interrupt checks of the dispatch loop) and, when set, parks on a condition variable after leaving any file-system call, incrementing a "parked" count.
- A thread that is blocked in a syscall that waits (`read` on a pipe or terminal, `poll`, `futex`, `nanosleep`; the kernel marks these with `task->blocking`) counts as parked as long as it holds no file-system lock; it parks for real if it wakes before the pause ends.
- The app sets the flag and waits until the parked count equals the number of guest threads, with a timeout (proposed: 2 seconds). On timeout it clears the flag and reports failure; it never clones a root that is not quiesced.
- With every thread parked, the app takes the fakefs database lock, runs `PRAGMA wal_checkpoint(TRUNCATE)`, copies `meta.db` with the SQLite online backup API (`sqlite3_backup_init` / `step` / `finish`) into the snapshot directory, calls `msync` on shared file mappings, clones `data/` with `clonefile`, releases the lock, and clears the flag. Guest time stops for the duration of the clone; timers and sleeps continue afterwards as after an ordinary suspension.

The pause must be taken from a host thread that is not a guest thread, and the clone must not run on the main thread (it can take seconds for a large root).

### Restoring

A root cannot be replaced while its guest runs: open files would point into the old tree. Restore is therefore staged:

1. `snapshot-root restore NAME` writes `.pending-restore` and asks the user to restart the session (or the app offers a "restart now" button).
2. At the next launch of that root, before mounting it, the app takes a safety snapshot of the current root (`pre-restore-TIME`, a clone, no quiescing needed because nothing runs), then renames `data/` and `meta.db` aside, clones the snapshot's `data/` and copies its `meta.db` into place, deletes the aside copies, and removes `.pending-restore`. Each step is a rename or a clone into a temporary name, so a kill during it leaves either the old or the new root plus the pending marker, and the next launch repeats the step.
3. Clones get new inode numbers. The fakefs already detects this: it stores the inode number of `meta.db` in the database and, when it differs at mount, rebuilds the inode mapping from the paths and recreates hard links (`fs/fake-rebuild.c`). The first mount after a restore therefore takes time proportional to the number of files, once.

### Storage accounting

A clone costs only metadata until files diverge; afterwards every block written on either side is new. `stat` reports the full size of a cloned file, and iOS offers apps no call that tells how many blocks two clones share, so the space a snapshot holds can only be estimated: the app walks the live root and adds up the allocated size of files modified after the snapshot was taken (an upper bound on the blocks that diverged). The estimate is stored in `info.json` at the next `list` and refreshed when older than a day.

`status` shows the free space of the container's volume, and `create` is refused below a threshold (proposed: 2 GiB free or 10 % of the volume). Snapshots count against the app's storage in Settings, which users should know.

### What this gives the guest

`termios snapshot` remains the tool for project trees and git repositories. Host snapshots cover what that command cannot: the whole root including `/usr`, `/etc`, and installed packages, taken in about a second with the guest paused, and restored as a unit. `termios snapshot auto` could call `snapshot-root create` first when the app supports it.

### Checks for the implementation

- Linux CI (emulator): pause and resume with threads in `write`, `futex`, `poll`, and a busy loop; the pause times out when a thread spins in a long native-offload call; a writer started after the pause blocks until resume.
- Copying the database with the backup API while another connection writes produces a database that passes `PRAGMA integrity_check`.

## Tests

```sh
cd tools/snapshot/tests
python3 -m unittest -v test_snapshot
```

The tests build trees with symlinks (relative, absolute, dangling, to directories), hard links within and across directories, names with spaces, newlines, non-UTF-8 bytes, and Unicode, a FIFO, set-user-ID and sticky modes, nanosecond times, a 10 MiB file, a 12 MiB sparse file, and, as root, foreign owners. On those trees they check:

- create, list, show, diff, and restore round trips that reproduce every recorded property;
- partial restores, `--dry-run`, `--no-delete`, and `--to`;
- excludes and `.gitignore`;
- deduplication across names and snapshots, and the chunk-level saving on a large file;
- `kill -9` of `create` and of `restore` at random points, then consistency, `verify`, `--resume`, and the safety snapshot;
- locking;
- a damaged object detected by `verify` and refused by `restore`;
- `browse`;
- retention by count, time buckets, pins, and size;
- `auto`;
- git mode leaving the index, `HEAD`, branch, stash, and working tree unchanged.

`TSNAP_REPORT` names a Markdown file for measurements, `TSNAP_KILL_ROUNDS` the number of kills per test.

`.github/workflows/snapshot-tests.yml` runs the tests on `ubuntu-latest` and inside the Termios guest on `ubuntu-24.04-arm`. For the guest, it builds the command-line runtime, creates the Alpine fakefs from the minirootfs pinned in `app/GuestARM64.xcconfig` after checking its SHA-256, installs `python3`, `git`, `bash`, and `zsh` with `apk`, and runs `tools/snapshot/tests/guest-run.sh`, which also runs the capability probe and the [session journal](SESSION_JOURNAL.md) tests in the guest.
