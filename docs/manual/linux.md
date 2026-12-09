# The Linux system

Part of the [Termios manual](README.md). The facts below come from the build
configuration and the source; speeds were measured on a Linux ARM server.

## Alpine Linux

The guest is the Alpine Linux 3.24.2 minimal root filesystem for 64-bit ARM
(`aarch64`), unpacked from the app on first launch. Alpine uses BusyBox for
the basic commands and musl as its C library, and installs software with
`apk`. The [Alpine wiki](https://wiki.alpinelinux.org/) applies to Termios
for everything that does not depend on the kernel or on hardware.

`uname -r` reports `4.20.69-termios`: the kernel is Termios's own
implementation of the Linux system calls, not a Linux kernel. The host name is
the device name on iOS 16 and later, and programs cannot change it.

## Installing software

The package lists are those of the Alpine 3.24 `main` and `community`
repositories. Install packages as on any Alpine system:

```sh
apk update
apk add git python3 nodejs npm openssh-client jq
apk search -v ripgrep
```

Packages for `aarch64` work when they need only what the guest kernel
provides; see [Limits and known problems](troubleshooting.md#limits-and-known-problems)
for what it lacks. Language package managers (`pip`, `npm`, `cargo`, `go`)
work in the same way as on Alpine. Updating the app does not update the
installed packages; run `apk upgrade` for that.

## Users and administrator commands

A system set up on the first launch
([First launch](getting-started.md#first-launch)) has a normal user, a member
of `wheel`, and every session logs in as that user. `root` can change and
read everything in the guest, and some tools refuse to run as `root`, so
everyday work runs as the user and only single commands run as
administrator.

`sudo` runs one command as `root`:

```sh
sudo apk add git         # one command
sudo -i                  # root's login shell, in /root
sudo -s                  # root's shell in the current folder
sudo -i apk upgrade      # a command run by root's login shell
sudo -n true             # fails instead of asking
```

Each time, Termios shows the command, the folder and the user ("Run as
administrator: apk add git") and asks for Face ID, Touch ID or the device
passcode. Only after that does the command start, as `root`, in place of
`sudo`. The command runs with a fresh environment: `PATH` is
`/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` (a command
name is looked up there, never in the caller's `PATH`), `HOME` is `/root`,
`SUDO_USER`, `SUDO_UID`, `SUDO_GID` and `SUDO_COMMAND` say who asked for
what, and only the terminal, language and time zone settings are kept.
`sudo -u` accepts only `root`; `-E`, `-H`, `-P` and `-S` are accepted and
ignored.

The approval is the **Administrator commands** permission in Settings >
Permissions ([Permissions](permissions.md)):

| Level | `sudo` |
|---|---|
| Ask every time (default) | Each command asks. |
| Ask once per session | One approval covers every `sudo` until Termios goes to the background or 15 minutes pass without one; `sudo -k` ends it. Off by default. |
| Off | `sudo` asks for the user's password through `doas` instead. |

There is no "Always": no program gets `root` without the device owner.
"Use Face ID for sudo" on the setup screen sets this permission. When the
prompt is cancelled, or Face ID fails, `sudo` falls back to the password
through `doas` (`permit :wheel` in `/etc/doas.d/termios.conf`, asking every
time). `doas` comes from the Alpine `main` repository, so it is installed
with the chosen tools once a network connection is there; until then only
the approval on the device works. `doas` can also be used directly.

`sudo` refuses to run for a program that is being traced (debugged), since a
tracer could change the command after the approval. A system that was not
set up, or where Skip was chosen, logs in as `root`; `sudo` then runs the
command without asking.

Further users are created with BusyBox `adduser`. To log in as another user
in every new session, change **Launch cmd** in the advanced settings (see
[Settings](getting-started.md#settings)) to `/bin/login -f USER`.

## Services

`/sbin/init` starts the guest, but the minimal root filesystem has no service
manager. Installing OpenRC is possible, but it mounts a fresh `/run`, which
hides the status files Termios keeps in `/run/termios`.

## What is slow

Every instruction is interpreted. On a Linux ARM server, running the same
work in the guest and natively gave these ratios:

| Work | Guest time compared with native |
|---|---|
| `apk add` of a 474 MiB compiler toolchain | 14 times |
| Compiling C, Objective-C and C++ files | 17 to 24 times |
| Python scripts | about 30 times |

A phone is slower than that server, so expect compiling, large package
installs and test suites to take minutes where they take seconds elsewhere.
Programs that wait for the network or the user are not noticeably slower.
Files in folders mounted from the Files app add a cost per file operation;
see [Files in and out](files.md#working-in-a-mounted-folder).

Termios sets these defaults for every program, because the interpreter
handles some runtimes badly otherwise:

| Setting | Effect |
|---|---|
| Node.js starts with `--jitless` and a 512 MiB heap limit | No JIT compiler; JavaScript runs in V8's interpreter. |
| `GOMAXPROCS=2`, `GODEBUG=asyncpreemptoff=1` | Go programs use two threads and no asynchronous pre-emption. |
| `JSC_useConcurrentGC=0`, `JSC_numberOfGCMarkers=1` (also with the `BUN_` prefix) | JavaScriptCore and Bun collect garbage on one thread. |
| `PYTHONMALLOC=malloc`, `PYTHONDONTWRITEBYTECODE=1` | Python uses the system allocator and writes no `.pyc` files. |
| `PIP_PROGRESS_BAR=off` | pip prints no progress bars. |

All but `PYTHONMALLOC` are added to each program's environment only when the
variable is not already there, so a value set in a shell profile wins.
`NO_COLOR` is not set: programs print in colour unless the user sets it.
Overriding the Go and JavaScriptCore settings can bring back the failures
they avoid ([Limitations](../LIMITATIONS.md#runtime-compatibility-settings)).

## Where files live

| Guest path | What it is |
|---|---|
| `/` | The guest filesystem, stored in the app's own storage on the device. |
| `/home/USER` | The home directory of the user made on the first launch. |
| `/root` | The home directory of `root`. |
| `~/Inbox` | Files sent to Termios from other apps ([Files in and out](files.md#the-inbox)). |
| `/mnt/NAME` | Folders mounted from the Files app ([Files in and out](files.md#folders-from-the-files-app)). |
| `/run/termios` | Status files of the app: keep-alive, events, memory ([Keeping work alive](background.md#status-files)). |
| `/usr/local/bin` | The `termios` commands. The app creates placeholder files here for them; a file of your own with the same name is never replaced. |

The Linux system is kept in the app's storage, outside the Files app, and
survives app updates. Settings > Filesystems lists the systems installed in
the app; it can export one as a `.tar.gz` archive, import an archive as a new
system, and choose which one starts. Exporting is the way to keep a copy of
the whole guest before an experiment or before deleting the app; what
deleting the app removes is decided by iOS.

### Device backups

The Linux systems are kept out of iCloud and computer (Finder) backups, because
they hold everything programs store: SSH keys, tokens, sign-ins and
transcripts. Restoring the phone from a backup therefore brings back Termios's
settings and the files in its shared folder (`/mnt/Termios`), but not the
Linux systems: Termios starts again with a fresh system, and everything
installed or created inside the old one is gone unless it was exported. Keys,
secrets and permissions that Termios keeps in the iOS Keychain are restored
only as iOS restores Keychain items, which this setting does not change.

Settings > Filesystems > **Include Linux Files in Device Backups** (off by
default) puts the systems into backups; a restore then brings them back as
they were when the backup was made, secrets included. Use it only with
backups you trust, such as encrypted computer backups or iCloud with Advanced
Data Protection.

When an update of the app brings new versions of a few files it manages,
they replace the old ones at the next start: `/etc/motd`, `/etc/resolv.conf`,
`/etc/profile.d/termios-terminal.sh`, two JavaScript helper files in
`/lib` and the `termios-*` helper programs and their files
([the full list](../FILES.md#updating-termios)). Changes made to those files
are lost at such an update. The
clipboard helpers `pbcopy`, `pbpaste`, `xclip`, `xsel`, `wl-copy`,
`wl-paste`, `termux-clipboard-get` and `termux-clipboard-set` in
`/usr/local/bin` and their script `/usr/local/share/termios/clipboard.sh`
are rewritten at every start while they carry the `Termios-managed` line;
a file of the same name without it is left alone, and none is created next
to a program of that name installed with `apk`.

## Disk space

The guest has no quota of its own: it uses the free space of the device. `df`
shows the device's volume, and `termios info` reports `disk_free`,
`disk_total` and `disk_available_for_important_usage` in bytes. Package caches
and build output grow quickly on a phone; `npm cache clean --force` and
`pip cache purge` free space, and the iPhone Storage page of the iOS Settings
app shows how much Termios uses.

## Networking

Programs use the device's network connection directly: `apk`, `git`, `ssh`,
`curl` and `wget` work as on any Linux system, and so does `ping`. Name
servers come from iOS and are written to `/etc/resolv.conf` when the network
changes. The first connection to a device on the local network makes iOS ask
for local network access.

A server started in the guest, such as `python3 -m http.server`, listens on
the phone, where Termios and other apps on the same phone reach it at
`127.0.0.1`. Other devices reach it only while **Allow servers on the local
network** is on in Settings > Permissions, which is off by default: until
then a server that listens on every address listens on `127.0.0.1` only, and
one that names the phone's Wi-Fi or VPN address fails with "Permission
denied" ([Servers reachable from other devices](permissions.md#servers-reachable-from-other-devices)).
Servers stop answering while iOS suspends Termios (see
[Keeping work alive](background.md)). `termios sshd` sets up an SSH server
for logging in from another computer
([Log in from another computer](../INBOUND_ACCESS.md)).

Outgoing connections are not limited by that setting. `sshfs`, through the
guest's own FUSE support, mounts a folder of another computer that accepts
SSH logins ([FUSE](../FUSE.md)):

```sh
apk add sshfs
mkdir -p /mnt/laptop
sshfs -o reconnect,ServerAliveInterval=15,ServerAliveCountMax=3 user@laptop.local:/home/user/project /mnt/laptop
umount /mnt/laptop
```

The mount is seen by Linux programs only, not by the Files app, and is not
restored after iOS ends the app.

Tools such as `ip addr` that list network interfaces through route netlink
get no answer in the app: that support is an opt-in of the Linux command-line
build ([Netlink and Tailscale](../NETLINK_TAILSCALE.md)). `termios network`
prints the interfaces instead. There is no TUN device, so VPN clients that
create a network interface do not work.
