# Second userland (Debian and Ubuntu under chroot)

`tools/guest/termios-distro` installs a Debian or Ubuntu arm64 root filesystem
(glibc) under `/distros/NAME` inside the Alpine guest and runs programs in it
with `chroot`. The emulator has no namespaces, no `sysfs` and no bind mounts, so
the tool works with what the kernel offers and reports the rest.

## Commands

| Command | Effect |
|---|---|
| `termios distro install NAME [--distro debian\|ubuntu] [--suite S] [--mirror URL] [--include PKGS] [--slim] [--keep-cache] [--force]` | Install a root. `debian` uses Debian's `debootstrap` (from Alpine's package) with `--force-check-gpg` and the Debian archive keyring; `ubuntu` downloads the official `ubuntu-base` tarball from cdimage.ubuntu.com and checks a pinned SHA-256. Free space is checked first. Downloads are resumable and kept until the install finishes. |
| `termios distro login NAME [--user U] [-- CMD]` | Mount `/proc`, `/dev/pts` and `/dev/shm`, refresh DNS, and start a login shell or CMD. |
| `termios distro run NAME [--user U] -- CMD` | Run one command. |
| `termios distro list` | Installed roots, state and size. |
| `termios distro remove NAME [--yes]` | Unmount, move shared directories back out, delete. |
| `termios distro adduser NAME USER [--uid N]` | Create a non-root user (entered with `su`). |
| `termios distro mount-home NAME [PATH] [--relocate]` | Share a directory at the same path. Uses `mount --bind` when the kernel supports it; otherwise `--relocate` moves PATH into the root and leaves a symbolic link at PATH. `unmount-home` undoes it. |
| `termios distro dns NAME` | Copy `/etc/resolv.conf` and `/etc/hosts` from the guest. |

Installed roots get `policy-rc.d` (no daemons started by package scripts),
`APT::Install-Recommends "false"` and `Acquire::Languages "none"`. `--slim` adds
dpkg path excludes for documentation, manual pages and translations.

## Results on Linux CI

Measured with `.github/workflows/distro-gui-tests.yml` on `ubuntu-24.04-arm`,
emulator CLI release build, Alpine 3.24.2 guest. Results are from run
46805779602 unless marked otherwise.

| Item | Result |
|---|---|
| `install ubuntu` (24.04.5 base, 28.6 MB download) | Works: 54 s, 106 MB unpacked. |
| Resume after a cut-off download | Works: `wget -c` continues, checksum verified. |
| `run`, `login` with a shell on stdin, `getent hosts` | Works. |
| `adduser` and `login --user`/`run --user` (arguments with spaces and quotes) | Works; `su` calls `keyctl`, which returns `ENOSYS` without harm. |
| `mount-home` with `mount --bind` | Fails: the kernel accepts only `MS_RDONLY`, `MS_NOSUID`, `MS_NODEV`, `MS_NOEXEC` and `MS_SILENT` (`fs/mount.c`), so `MS_BIND` gives `EINVAL`. |
| `mount-home --relocate` and `unmount-home` | Works: the same files are visible from both sides. |
| `list`, `remove` | Works. |
| `apt-get update` inside Ubuntu or Debian | Fails: `E: Problem with MergeList /var/lib/apt/lists/..._Packages`, then `The package lists or status file could not be parsed or opened`. The downloads succeed; reading the large index back fails. |
| `install debian` (debootstrap in the guest) | Works: 961 s, 240 MB (it failed in `ldconfig` with SIGABRT in run 46592621338). `dpkg` calls `sync_file_range`, which returns `ENOSYS` without harm. |
| `run debian -- bash --version` | Works. |

The chroot test matrix in `tests/distro/debian-chroot.sh` uses a Debian root
built natively with Debian's own `debootstrap` 1.0.141 and probed under the
emulator. In run 46805779602 these work: bash, coreutils, procps, glibc NSS
lookups, `apt-get --version`, `dpkg --audit`, `dpkg` installs from local
packages, Python 3 with threads, `ssl`, `sqlite3` and `asyncio` subprocesses,
Perl, GCC with pthreads, curl over HTTPS, `locale-gen`, `start-stop-daemon`,
`su` and `runuser`, Node.js 24.22.3 with npm and worker threads, and the .NET
10.0.15 runtime's `--info`. These fail:

| Item | First error |
|---|---|
| `apt-get update`, `apt-get install` | `E: Problem with MergeList /var/lib/apt/lists/deb.debian.org_debian_dists_trixie_main_binary-arm64_Packages` |
| Python `multiprocessing.Pool` | `PermissionError: [Errno 1] Operation not permitted` (semaphore in `/dev/shm`) |
| Git, Go, rustup inside the chroot | `fatal: Invalid path '/distros': No such file or directory`; Go: `fork/exec /distros/debian/usr/local/go/bin/go: no such file or directory`. Paths the kernel reports inside a chroot (the executable or working directory) still carry the chroot's own prefix. |
| .NET console program | the runtime reports the framework missing (`app-launch-failed`) |
| `service cron start` | `/etc/init.d/cron: No such file or directory` (the package install failed with apt) |
| `setpriv`, `unshare --user`, bubblewrap, strace | `prctl`, namespaces and `PTRACE_SETOPTIONS` are missing (see below) |
| proot | hangs (300 s timeout, no output) |

The `apt-get update` check in that script passed on the text "Reading package
lists" alone in run 46805779602; it now also requires that apt prints no `E:`
line.

## Kernel features glibc userlands need

From `tests/distro/sysprobe.c`, which runs each probe in its own process and
compares the result with the same binary on the runner's kernel. The table
lists the emulator results from the musl build in the Alpine guest; the glibc
run under chroot uses the same probes.

| Feature | Emulator result | Effect |
|---|---|---|
| `AT_HWCAP` | `0x3` (FP, ASIMD); `AT_HWCAP2` 0; no `AT_MINSIGSTKSZ`, no vDSO | glibc selects generic string functions; no instruction the interpreter lacks is chosen by IFUNC. |
| `execveat(fd, "", ..., AT_EMPTY_PATH)` | `EFAULT` (syscall 281 is wired to `execve`) | `fexecve` fails; glibc only falls back to `/proc/self/fd` on `ENOSYS`. |
| `clone3` with `CLONE_PIDFD` | `EINVAL` | Plain `clone3`, `posix_spawn`, threads work. |
| `pidfd_send_signal` (424), `futex_waitv` (449), `epoll_pwait2` (441), `landlock_create_ruleset` (444) | missing | Programs with fallbacks continue; xz calls landlock on every run. |
| `unshare` (97), `seccomp` (277) | `ENOSYS` | No user namespaces: bubblewrap, Flatpak-style sandboxes and rootless containers cannot work. |
| `prctl` | only `PR_SET_NAME` and `PR_SET_KEEPCAPS`; `PR_SET_NO_NEW_PRIVS`, `PR_GET_NAME`, `PR_SET_PDEATHSIG`, `PR_GET_DUMPABLE`, `PR_CAPBSET_READ` and others give `EINVAL` | Runtimes and service managers that check these fail or warn. |
| `openat2` | `EINVAL` | |
| `fcntl(F_OFD_SETLK)` | `EINVAL` | |
| `splice` file to pipe | `EINVAL` | |
| `fsetxattr` | `EOPNOTSUPP` | |
| `inotify` | accepted but no events | |
| robust mutex whose owner dies | hangs (no `EOWNERDEAD`) | |
| `memfd_create` then `ftruncate` | `EINVAL` | Blocks Wayland and any shared-memory buffer (see [GUI](GUI.md)). |
| `shmat` after `IPC_RMID` | refused (Linux allows it until the last detach) | |
| read of a `PROT_NONE` page between mapped pages | no fault (the documented 16-page recovery) | |
| `/proc/sys`, `/proc/loadavg`, `/proc/filesystems`, `/sys` | absent | |
| `faccessat2`, `close_range`, `statx`, `getrandom`, `membarrier`, `rseq`, threads, `posix_spawn`, `vfork` | work | |

Minimal reproductions are the `repro:` strings printed by `sysprobe`; for
example the memfd failure is:

```c
int fd = memfd_create("x", MFD_CLOEXEC);
ftruncate(fd, 65536);   /* EINVAL under the emulator */
```

## Settings that avoid known problems

- `GLIBC_TUNABLES=glibc.pthread.rseq=0` disables rseq registration if a
  program fails in it.
- dpkg `force-unsafe-io` (file `/etc/dpkg/dpkg.cfg.d/unsafe-io`) skips fsync
  calls during package installs; it trades crash safety for speed.
- `proot` is in Alpine (`apk add proot`); it relies on `ptrace` and is tested by
  `tests/distro/debian-chroot.sh proot`.
