# The Linux system

Part of the [Termios manual](README.md). The facts below come from the build
configuration and the source; speeds were measured on a Linux ARM server.

## Alpine Linux

The guest is the Alpine Linux 3.24.2 minimal root filesystem for 64-bit ARM
(`aarch64`), unpacked from the app on first launch. Alpine uses BusyBox (one
small program) for the basic commands and musl as its C library, and installs
software with `apk`, its package manager. The
[Alpine wiki](https://wiki.alpinelinux.org/) applies to Termios for everything
that does not depend on the kernel or on hardware.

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
provides; see [Limits](troubleshooting.md#limits)
for what it lacks. Language package managers (`pip`, `npm`, `cargo`, `go`)
work in the same way as on Alpine. Updating the app does not update the
installed packages; run `apk upgrade` for that.

## Users and administrator commands

A system set up on the first launch
([First launch](getting-started.md#first-launch)) has a normal user, a member
of the group `wheel`, and every session logs in as that user. `root`, the
administrator, can change and read everything in the guest, and some tools
refuse to run as `root`, so everyday work runs as the user and only single
commands run as administrator.

`sudo` runs one command as `root`:

```sh
sudo apk add git         # one command
sudo -i                  # root's login shell, in /root
sudo -s                  # root's shell in the current folder
sudo -i apk upgrade      # a command run by root's login shell
sudo -n true             # fails instead of asking
```

Each time, Termios opens a prompt titled "Run as administrator". It shows the
command, the folder, the user, where the command was typed, whether that tab
is the one on screen, and the program that asks
("Run as administrator: apk add git", "Typed in: tab 1 of 2 (/dev/pts/0),
its foreground program", "Its tab on screen: yes", "Asked by: sh (pid 812,
parent login, /dev/pts/0)"). The command is always shown whole: one too long
for the prompt (about 400 characters) is refused, and belongs in a script that
is then run with `sudo`.

The prompt has two buttons. **Confirm** goes straight to Face ID, Touch ID, or
the device passcode, and the command runs once that succeeds. **Deny**, or a
cancelled or failed Face ID or passcode, refuses that one command and nothing
more: the next `sudo` asks again at once. Both buttons are always in the same
places on the screen, whatever the command. A prompt that appears within 3
seconds of the last one closing says "A new request, right after the last
one" and takes no tap for its first 2 seconds, so a tap meant for one prompt
cannot approve the next.

After a refusal, only the limit on prompts applies: three at once, then one
every 10 seconds, shared by every request made from the terminal. `sudo` says
when the limit refused it, and how long to wait. A program that keeps running
`sudo` can still bring up a prompt every 10 seconds; safe mode in Settings >
Permissions stops that, because in safe mode `sudo` refuses.

"Typed in" states facts of the kernel: whether the request comes from one
of Termios's tabs, and whether from the program in front in that tab at that
moment. The row tells where a request was **not** typed: "NOT a Termios tab"
for a terminal of another program (tmux, `termios session`, `termios keep`,
ssh, or `script`) or for a program with no terminal, and "BACKGROUND" for a
program in the background of a tab. It does not tell that the device owner
typed the command: a program running in that tab (an agent started there) is
the program in front, a program in the background of the tab can bring itself
to the front (as on Linux), and a program of the user can make the user's
shell in any tab run a command.

"Its tab on screen" comes from the app, and no guest program can change it.
The row says "yes" only when the request comes from the tab shown behind the
prompt. Approve a command only when it is the one just typed in
the tab on screen. The program names in "Asked by" are the ones programs
give themselves; the process id and the terminal are the kernel's.

When a program of the user could change what runs or what it reads, the
prompt adds a row "USER can change: ...". It can name the folder the command
runs in (`sudo make install`, `sudo git pull`, `sudo python3 -m
pkg`, `sudo npm install -g .`, and `sudo pip install .` run what is there), the
program file, and every argument that names an existing file or folder
(also the value in `NAME=VALUE` and `--option=VALUE`). Each is named when it
is the user's, writable by them, a folder they can add files to, or on a path
through a folder of theirs. Approving the command approves whatever these
files and folders hold when the command starts. Text that is not a file name,
such as the script of `sh -c '...'`, is not checked.

From the moment `sudo` starts, its working folder, root and umask, and its
descriptor table, are its own, even when the program that ran `sudo` shared
them with another process, so no other process can move the folder the
prompt shows. If the folder is renamed, or the program file replaced, while
the prompt is up, `sudo` refuses.

Only after the approval does the command start, as `root`, in place of `sudo`.
It keeps standard input, output, and error, and every other open file is
closed; its umask has at least `022`. The command runs with a fresh environment:
`PATH` is
`/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` (a command
name is looked up there, never in the caller's `PATH`), `HOME` is `/root`,
`SUDO_USER`, `SUDO_UID`, `SUDO_GID`, and `SUDO_COMMAND` say who asked for
what, and only the terminal, language, and time zone settings are kept.
`sudo -u` accepts only `root`; `-E`, `-H`, `-P`, and `-S` are accepted and
ignored.

The approval is the **Administrator commands** permission in Settings >
Permissions ([Permissions](permissions.md)):

| Level | `sudo` |
|---|---|
| Ask every time (default) | Each command asks. |
| Off | `sudo` asks for the user's password through `doas` (another program that runs commands as `root`) instead. |

There is no "Always" and no "Ask once per session": every command is
approved on its own, since no tie to a tab or session keeps out a program of
the same user (one started in that tab is its program in front). A level
stored by an earlier version as "once per session" reads as "Ask every
time". `sudo -k` is accepted and does nothing.

"Use Face ID for sudo" on the setup screen sets this permission. When Face
ID fails or is cancelled, the system's own sheet asks for the device
passcode; cancelling that too refuses the command. The Linux password does
not make the user `root` while approval is on: only with the level Off, and
not in safe mode, does `sudo` hand over to `doas`, and only then does the
rule for it exist (`permit :wheel` in `/etc/doas.d/termios.conf`, asking
every time). Termios writes that file when the level is set to Off,
removes it when the level is on again or safe mode comes on, and checks it
at each launch before any program starts. If the file cannot be removed,
`doas` loses its set-user-ID bit (the mark that lets a program run as its
owner, here `root`) and `sudo` refuses until the file is removed.

`doas` comes from the Alpine `main` repository, so it is installed with the
chosen tools once a network connection is there. The password has at least 8
characters; it also guards the login.

The difference matters for a program running as the user: it can draw a
password prompt in the terminal that looks exactly like `sudo`'s or
`doas`'s and read what is typed, but it cannot draw the system's Face ID
or passcode sheet. With approval on, a password prompt in the terminal is
never Termios asking.

`sudo` refuses to run for a program that is being traced (debugged), since a
tracer could change the command after the approval. A system that was not
set up, or where Skip was chosen, logs in as `root`; `sudo` then runs the
command without asking.

### What the normal user cannot do

The normal user is a security boundary inside the guest: a program running
as that user, an agent program for example, cannot become `root` or act as
`root` without the device owner approving the exact command. The emulated
kernel applies the Linux permission rules for that:

- Files: the owner, group, and other permission bits, with the user's
  supplementary groups. Only the owner or `root` changes a file's mode or
  times (anyone allowed to write it may set its times to now); only `root`
  changes its owner, and the owner may change its group only to one of their
  own groups. Truncating needs write permission. Writing to, truncating, or
  changing the owner of a set-user-ID or set-group-ID program clears those
  bits.
- Shared folders such as `/tmp` (the sticky bit): only the owner of a file,
  or of the folder, removes or renames it. A link in such a folder that
  belongs to someone else is not followed, by `root` either, and a hard link
  needs a file the user owns or may read and write, never a set-user-ID one.
- Only `root` mounts or unmounts file systems (any kind, FUSE included),
  changes the root folder (`chroot`), makes device files, or sets the
  supplementary groups.
- Processes: another user's process, and one that raised its ids (a
  set-user-ID program, or a command run by `sudo`), cannot be read or
  changed through `/proc/PID/mem`, `maps`, `auxv`, or `process_vm_readv`. A
  `/proc/PID/mem` opened before a program raised its ids stops working at the
  raise. A process that shares its descriptor table or folder state with the
  user's program gets copies of its own at the raise.
- What the system runs as `root` at start or on login does not take the
  user's files: a new session's start command is honoured only from a file
  of the session's own user; `termios keep` programs and `termios service`
  services started at boot run as the user who owns their records; the
  first-launch setup writes the user's own files as that user and never
  follows links in their home or walks the folders there as `root`, and
  `termios sshd` changes a login user's `~/.ssh` as that user.
- Files that come in from iOS (shared to Termios, opened in it, dropped on
  it) are written to `~/Inbox` as the user the terminal logs in as, never
  as `root`: a link at `~/Inbox` is refused.
- Native programs (`rg`) open files without the guest's permission checks,
  so they run only for `root`; for the user the guest's own program of the
  same name runs instead (install it with `apk`), see
  [Native programs](../NATIVE_PROGRAMS.md).
- A folder picked with `termios pick -d --at PATH` by a program of the user
  is mounted only below `/mnt`, `/media`, or a folder that user owns, never
  below `/root`.
- `termios session send` refuses to type into a session whose program in
  front runs as another user.

What the boundary does not cover:

- Defects of the emulated kernel or the app. The guest runs in one iOS
  process, so a program that exploits such a defect is not held by Linux
  users at all ([Security](../../SECURITY.md)).
- Phone features. Permissions in Settings > Permissions belong to the whole
  Linux system, not to a Linux user: a program of the normal user may ask
  for what `root` may ask for, under the same settings.
- What a `sudo` command does once approved. It runs as `root` with the
  caller's terminal; approve only a command that was just typed for this
  purpose, in the tab on screen ("Its tab on screen: yes").
- Programs of the user acting in a tab. A program the user runs in a tab
  (an agent, say) is that tab's program in front, and any program of the
  user may change the memory of the user's other programs, the shells in
  the tabs included (the Linux rule for one user). The prompt cannot tell
  such a request from one the owner typed; only the command it shows can.
- A `root` shell in a terminal the user's programs can type into. Inside
  tmux (`termios session`, `termios keep`) any program of the user can send
  keys to every pane with `tmux send-keys`, so never run `sudo -s`, `sudo -i`,
  or `su` there; use a Termios tab of its own.
- Prompts drawn in the terminal. A program can print anything, a password
  prompt that looks like `sudo`'s or `doas`'s included, and read what is
  typed. The system sheet with Face ID, Touch ID, or the passcode cannot be
  drawn by a guest program.
- The user's own files. Anything running as the user can change everything
  of that user, the shell start files included.
- Files outside the guest's permissions: folders mounted from the Files app
  (`/mnt/NAME`) belong to `root` in the guest, and an exported system
  holds every user's files.

Further users are created with BusyBox `adduser`. To log in as another user
in every new session, change **Launch cmd** in the advanced settings (see
[Settings](getting-started.md#settings)) to `/bin/login -f USER`.

## Services

`/sbin/init` starts the guest, but the minimal root filesystem has no service
manager. OpenRC, Alpine's usual one, can be installed, but it mounts a fresh
`/run`, which hides the status files Termios keeps in `/run/termios`.

## What is slow

Every instruction is interpreted. On a Linux ARM server, running the same
work in the guest and natively gave these ratios:

| Work | Guest time compared with native |
|---|---|
| `apk add` of a 474 MiB compiler toolchain | 14 times |
| Compiling C, Objective-C, and C++ files | 17 to 24 times |
| Python scripts | about 30 times |

A phone is slower than that server, so expect compiling, large package
installs, and test suites to take minutes where they take seconds elsewhere.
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
the app. There you can export a system as a `.tar.gz` archive, import an
archive as a new system, and choose which system starts. Exporting is the way
to keep a copy of the whole guest before an experiment or before deleting the
app; what deleting the app removes is decided by iOS.

### Device backups

The Linux systems are kept out of iCloud and computer (Finder) backups, because
they hold everything programs store: SSH keys, tokens, sign-ins, and
transcripts. Restoring the phone from a backup therefore brings back Termios's
settings and the files in its shared folder (`/mnt/Termios`), but not the
Linux systems: Termios starts again with a fresh system, and everything
installed or created inside the old one is gone unless it was exported. Keys,
secrets, and permissions that Termios keeps in the iOS Keychain are restored
only as iOS restores Keychain items, which this setting does not change.

Settings > Filesystems > **Include Linux Files in Device Backups** (off by
default) puts the systems into backups; a restore then brings them back as
they were when the backup was made, secrets included. Use the switch only with
backups you trust, such as encrypted computer backups or iCloud with Advanced
Data Protection.

An update of the app can bring new versions of a few files that Termios
manages, and these replace the old ones at the next start: `/etc/motd`,
`/etc/resolv.conf`, `/etc/profile.d/termios-terminal.sh`, two JavaScript
helper files in `/lib`, and the `termios-*` helper programs and their files
([the full list](../FILES.md#updating-termios)). Changes made to those files
are lost at such an update.

The clipboard helpers `pbcopy`, `pbpaste`, `xclip`, `xsel`, `wl-copy`,
`wl-paste`, `termux-clipboard-get`, and `termux-clipboard-set` in
`/usr/local/bin` and their script `/usr/local/share/termios/clipboard.sh`
are rewritten at every start while they carry the `Termios-managed` line;
a file of the same name without it is left alone, and none is created next
to a program of that name installed with `apk`.

## Disk space

The guest has no quota of its own: it uses the free space of the device. `df`
shows the device's volume, and `termios info` reports `disk_free`,
`disk_total`, and `disk_available_for_important_usage` in bytes. Package caches
and build output grow quickly on a phone; `npm cache clean --force` and
`pip cache purge` free space, and the iPhone Storage page of the iOS Settings
app shows how much Termios uses.

## Networking

Programs use the device's network connection directly: `apk`, `git`, `ssh`,
`curl`, and `wget` work as on any Linux system, and so does `ping`. Name
servers come from iOS and are written to `/etc/resolv.conf` when the network
changes. The first connection to a device on the local network makes iOS ask
for local network access.

A server started in the guest, such as `python3 -m http.server`, listens on
the phone, where Termios and other apps on the same phone reach it at
`127.0.0.1`. Other devices reach it only while **Allow servers on the local
network** is on in Settings > Permissions, which is off by default. Until
then, a server that listens on every address listens on `127.0.0.1` only, and
a server that names the phone's Wi-Fi or VPN address fails with "Permission
denied" ([Servers reachable from other devices](permissions.md#servers-reachable-from-other-devices)).
Servers stop answering while iOS suspends Termios (see
[Keeping work alive](background.md)). `termios sshd` sets up an SSH server
for logging in from another computer
([Log in from another computer](../INBOUND_ACCESS.md)).

Outgoing connections are not limited by that setting. `sshfs`, through the
guest's own support for FUSE (filesystems provided by ordinary programs),
mounts a folder of another computer that accepts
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
(the kernel's interface for network settings) get no answer in the app: that
support is an opt-in of the Linux command-line build
([Netlink and Tailscale](../NETLINK_TAILSCALE.md)). `termios network`
prints the interfaces instead. There is no TUN device, so VPN clients that
create a network interface do not work.
