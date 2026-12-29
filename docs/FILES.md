# Files

Termios keeps the Linux guest in its own filesystem inside the app container.
These are the ways files move between iOS and the guest filesystem:

| Direction | Way | Result |
|---|---|---|
| Both ways | The shared folder, On My iPhone > Termios | The same files in the Files app and at `/mnt/Termios` |
| Into the guest | A folder mounted from the Files app | The folder itself, read and written in place |
| Into the guest | `termios files` | Copies of picked files, or a mounted folder |
| Into the guest | `termios pick` | Copies of photos and videos from the photo library (see [guest commands](GUEST_COMMANDS.md#termios-pick)) |
| Into the guest | Open in, Copy to Termios, drag and drop | Copies in `~/Inbox` |
| Into the guest | `/dev/clipboard` | Text |
| Out of the guest | A mounted folder | Files written there are in the Files app at once |
| Out of the guest | `termios export` | Copies saved where the user picks in the Files app |
| Out of the guest | `termios share`, `termios open-in` | Copies handed to another app (see [guest commands](GUEST_COMMANDS.md)) |

`termios quicklook` shows a guest file with Quick Look without moving it.

## The shared folder

The app's own folder appears in the Files app under On My iPhone > Termios
(On My iPad on an iPad), and in the guest at `/mnt/Termios`. Both show the
same files: a file saved there from the Files app or another app's Save to
Files is in the guest at once, and a file written to `/mnt/Termios` is in the
Files app at once. Nothing has to be picked or mounted; the folder is mounted
again at every launch. On a computer, the same folder is shown through file
sharing in Finder or the Apple Devices app.

The first launch with the shared folder, after an install or after an
update from an earlier version, puts one file there, `README.txt`, unless a
file of that name is already there. `README.txt` says what the folder is; it
can be deleted and is not created again. At the first launch with the
folder, Termios also adds the link `~/Termios`, pointing to `/mnt/Termios`, in
the home directory of the user the terminal logs in as, unless something
already has that name. A link that is removed stays removed.

The shared folder is a mounted folder like those picked in the Files app and
follows the same rules (see [Behaviour of mounted folders](#behaviour-of-mounted-folders)):

- It goes through the same mount point rules and the same bind mount. Lookups
  inside it resolve one component at a time in the guest, and a symbolic link
  there is followed by the guest, never by iOS, so neither a link made in
  the guest nor `..` leads from it to other files of the app or the device.
  One gap is known: another app that writes the folder at the same moment
  (one the user lets into On My iPhone > Termios) can replace a folder with a
  link of its own while a guest program walks through it, and that link leads
  outside. Let only trusted apps write to the folder.
- Settings > Mounts and `termios mounts list` list it first, with the name
  `Termios` and `"builtin": true`. It cannot be removed, by Remove, by
  swiping, by `termios mounts remove`, or by Reset ios mounts; its Read-only
  switch works like that of any mount, at once.
- It is not mounted in safe mode, and neither is any folder picked in the
  Files app. The links their mounts leave in the root filesystem are replaced
  by empty directories at a launch in safe mode, so `/mnt/Termios` and the
  other mount points are empty then, and `termios mounts refresh` mounts
  nothing until safe mode is off.
- A mount is never placed over guest files: when `/mnt/Termios` already holds
  files or folders in the guest, from before this version, the shared folder
  is not mounted, and the mount list shows why. Move them away, for example
  with `mv /mnt/Termios /mnt/Termios.old`, then run `termios mounts refresh`.
  A folder picked earlier and mounted at `/mnt/Termios` keeps its place, and
  its mount name `Termios` becomes `Termios-2`; remove it to let the shared
  folder take that place.
- `/mnt/Termios` is not offered to folders picked later.

Termios itself does not read anything back from this folder. Themes made in
the app are kept in its private Application Support folder; themes kept in
Documents by earlier versions move there at the first launch. Files that iOS
copies in for Open in may pass through its `Inbox` folder on their way to
`~/Inbox` (see [The Inbox](#the-inbox)). Export container, in the advanced
settings, hands its copy of every root filesystem to a place picked in the
Files app and makes it in a temporary folder outside the shared folder, so
neither guest programs nor other apps see it. Earlier versions put that copy
in the folder `roots copy` inside the shared folder; delete it if it is still
there, since every guest program can read it at `/mnt/Termios/roots copy`.

## Mounting folders

A folder from any location the Files app can reach can be mounted into the
guest: On My iPhone, iCloud Drive, a USB or SD drive, an SMB server, or a
third-party provider. Mount one in either of these ways:

- Settings (the gear button) > Mounts > `+`, then pick the folder.
- In the terminal, `termios files -d`, which prints where the folder appeared:

```sh
$ termios files -d
{"display_name":"Projects","error":null,"host_path":"/private/var/mobile/Library/Mobile Documents/com~apple~CloudDocs/Projects","kind":"folder","mounted":true,"name":"Projects","path":"/mnt/Projects","read_only":false,"stale":false}
```

The folder appears at `/mnt/NAME`, where `NAME` is the folder's name with
characters other than letters, digits, `.`, `_`, and `-` replaced by `-`. When
`/mnt/NAME` is taken, `-2`, `-3`, and so on are added. `termios files -d --at
PATH` mounts the folder at another path instead, such as `~/src`. That path
must not exist yet or must be an empty directory, its parent must exist, and it
must not be inside another mount or contain one. A mount is never placed over
guest files: a mount point that holds files is refused.

A mount point is an ASCII path: the device's storage treats differently
encoded spellings of the same accented name as one name, which would let a
program reach a mounted folder under a spelling the mount table does not
know. Default mount points keep to ASCII by replacing other characters.

A program chooses the mount point, so where it may be is limited:

- below `/mnt`, `/media`, `/root`, or the home directory of the user running
  the command: allowed;
- at `/` or at or below `/etc`, `/bin`, `/sbin`, `/usr`, `/lib`, `/lib64`,
  `/proc`, `/dev`, `/run`, `/tmp`, `/sys`, `/var`, or `/boot`: never;
- anywhere else, such as `/srv/data` or `/home` itself: only after the user
  confirms a warning that names the exact path, because programs that use
  that path then see the picked folder instead.

The same rules apply when mounts are restored at launch; a mount made before
these rules at a path that now needs confirmation is reported as unavailable
until it is mounted again.

`--ro` mounts the folder read-only: creating, writing, deleting, renaming, and
`chmod` through the mount fail with `EROFS`, for root as well (see the table
below for the exceptions).

Termios keeps a security-scoped bookmark (a saved reference that lets the app
open a picked folder again) for each mount in its preferences and mounts every folder again at the next launch, also after an app update.
The app keeps access to the folder for as long as it stays mounted. When iOS
reports a bookmark as stale, for example after the folder was moved or
renamed, Termios replaces it with a new one and keeps the mount. A folder that
cannot be reached at launch, such as one on a drive that is not connected,
stays in the list with the reason, in the Mounts screen and in
`termios mounts list`; `termios mounts refresh` tries again without a restart.
Launch does not wait for a slow or offline provider: a folder whose bookmark
is not resolved within about a second and a half is listed as unavailable
(waiting for its provider), its mount point stays empty, and it is mounted as
soon as the provider answers.

Selecting a mount in the Mounts screen shows its Linux path, the folder, its
location on the device and whether it is available, and offers a read-only
switch that takes effect at once, Refresh, Copy Linux Path, and Remove.
`termios mounts remove NAME`, Remove, or swiping the row removes a mount and
its mount point, and forgets the modes and owners set in the guest for files
in it. Reset ios mounts, in the advanced section of Settings that appears after
holding the gear button for five seconds, removes all of them.
The files in the folder are never changed by removing a mount.

### iCloud Drive

Files in iCloud Drive that are not downloaded to the device may be missing in
the guest or fail to read, because the mount does not ask iOS to download
them. Open the folder in the Files app and choose Download, or Keep Downloaded
where it is offered, before working on it in the guest. iCloud Drive treats names that differ only in case as the same
file on other devices, so avoid such names in synced folders. Changes made in
the guest sync like changes made by any other app.

### External drives

A folder on a USB or SD drive stays mounted while the drive is connected.
After the drive is removed and connected again, run `termios mounts refresh`.
Drives formatted as FAT32 or exFAT do not store symbolic links, hard links, or
Unix permissions in the way APFS does, and treat names that differ only in
case as the same file.

### Other providers

Some file providers do not let a folder be picked, and some provide files only
when an app opens them through iOS file coordination. Mounted folders are read
and written with plain system calls, so files from such providers may appear
empty or missing in the guest. Copy those files in with `termios files`
instead, which receives a complete copy from iOS.

### Another computer over SSH

A folder of another computer can be mounted inside the guest with `sshfs`,
without the Files app: see [Mounting a folder from another computer](FUSE.md#mounting-a-folder-from-another-computer).

## Behaviour of mounted folders

A mounted folder is read and written directly, so other apps see changes at
once. Linux metadata that the folder cannot hold is kept in the guest
filesystem's metadata database, keyed by path:

| Property | Behaviour |
|---|---|
| Owner and group | Files appear as owned by root. `chown` works in the guest and is not visible to other apps. |
| Permission bits | New files get the mode the program asks for. Files created by other apps appear as `755` when they are executable and `644` otherwise, and folders as `755`; on a read-only mount without the write bits. `chmod` works in the guest and is not visible to other apps. |
| Renames and deletions in other apps | A file renamed by another app keeps its mode and owner when it is next looked up. A file deleted and recreated gets the default mode. |
| Symbolic links | Links created in the guest work in the guest; other apps see a regular file that contains the link target. Links created by other apps are links in the guest, and the guest resolves their targets in its own filesystem: a target outside the mounted folder, absolute or through `..`, never reaches other files of the device. |
| Hard links | Work, and are visible to other apps. |
| Case | Follows the volume that holds the folder. FAT32, exFAT, and case-insensitive APFS drives treat names that differ only in case as one file. |
| Timestamps | Modification times set in the guest reach the file, with nanoseconds. |
| Locks | `flock` locks are real locks on the file, also against other apps that use `flock`. POSIX record locks (`fcntl`) apply only between guest processes. |
| Renames across the mount boundary | `rename` and `link` between a mount and the rest of the guest, or another mount, fail with `EXDEV`, as across file systems on Linux; `mv` then copies. A host link in the folder therefore never moves into the rest of the guest's tree. Renaming or removing a mount point, or renaming a directory that contains one, fails with `EBUSY`. |
| Read-only mounts | Creating, writing, deleting, renaming, `chmod`, `chown` (also through a descriptor), setting times, and making hard links to files on the mount fail with `EROFS`. Switching a mount to read-only applies to files opened afterwards: descriptors and shared mappings already open for writing keep working until closed. |

A bind mount that root makes in the guest (`mount --bind`) of a mounted folder,
or of a directory above it, follows the same rules: the folder stays read-only
when it is, whatever the bind mount is remounted as.

`tests/mounts/run-mounts.sh` checks this behaviour on Linux with the same
filesystem code, and the "Mount tests" workflow runs it on every change to the
filesystem; its summary lists each result.

### Git repositories on mounted folders

Git works in a mounted folder: clone, commit, branch, checkout, `gc`, and
`fsck` behave as in the guest filesystem. Executable bits and symbolic links
made in the guest exist only for the guest, so another app that reads the same
repository, such as a Git client or an editor, sees files whose mode changed
and symbolic links that turned into regular files, and reports them as
modified. These settings in the repository's own configuration make git
ignore those differences on both sides:

| Setting | Why |
|---|---|
| `core.fileMode false` | Mode changes made in the guest are not visible to other apps. |
| `core.symlinks false` | Links are checked out as small files containing the target, as other apps see them. |
| `core.ignoreCase` | `true` on volumes that treat names differing only in case as one, `false` otherwise. |
| `core.trustctime false` | Change times on a mounted folder do not show content changes reliably. |
| `safe.directory` | In `~/.gitconfig`: files on a mounted folder belong to root, which git otherwise refuses for other users. |

`termios files -d --git` finds the repositories at the top of the picked
folder or one level down, whose `.git` is a folder and not a link. After
asking for confirmation, it writes the `core` settings into each repository's
`.git/config` and the repositories' guest paths to `safe.directory` in the
caller's `~/.gitconfig`. `--git` cannot be combined with `--ro`, which leaves
the folder unchanged. The output gains a `git` member with `repositories`,
`settings`, and `applied`. For a repository
cloned later, set the same values with `git config`.

## Limits

- At most 32 folders and files can be mounted at once, the shared folder
  included, so 31 can be picked in the Files app.
- Guest metadata for files in a mounted folder is matched to the host file by
  device, inode, birth time, size, and modification time. A file renamed by
  another app keeps its mode and owner when it is next looked up; a file
  deleted and recreated gets the default mode. Entries for files that other
  apps deleted stay in the metadata database until the folder is unmounted.
- Switching a mount to read-only applies to files opened afterwards.
- Lookups inside a mounted folder resolve one path component at a time, and
  the guest resolves host links itself, so a link never leads outside the
  folder. If another app replaces a folder with a link during that lookup,
  between the moment the guest checks a component and the moment the host
  opens the path, the host follows the new link for that one operation. Other apps that write
  the mounted folder at the same moment as the guest are the only way this
  can happen.

## Performance

Every file operation on a mounted folder goes to the folder directly. Reading
and writing large files is as fast as in the guest filesystem. Operations on
many small files, such as `git status` in a large repository, a package
install, or a build, cost more in a mounted folder, and much more on iCloud
Drive or a network share. Keep source code in a mounted folder and put build
output, dependency trees (`node_modules`, `target`, `.venv`), and caches in the guest
filesystem, for example in `~/build`, linked or configured from the project.

## termios files

```sh
termios files [-m] [-t TYPE]... [--to DIR | --in-place [--ro]] [-T SECONDS]
termios files -d [--at PATH] [--ro] [--git] [-T SECONDS]
```

Presents the system document picker and prints one JSON object.

| Option | Effect |
|---|---|
| (none) | Copy one picked file into the current directory. |
| `-m` | Allow several files. |
| `-t TYPE` | Offer only files of this type: a file name extension such as `pdf`, a type identifier such as `public.image`, or a MIME type such as `text/csv`. Repeat it, or separate types with commas, to offer several. |
| `--to DIR` | Copy the files into `DIR` instead. |
| `--in-place` | Mount each picked file at `/mnt/NAME` instead of copying it; the file is then read and written in place. |
| `-d` | Pick a folder and mount it, as in [Mounting folders](#mounting-folders). |
| `--at PATH` | With `-d`, mount the folder at `PATH`. |
| `--ro` | Mount read-only. |
| `--git` | With `-d`, offer the git settings for the repositories in the folder (see [Git repositories](#git-repositories-on-mounted-folders)). |
| `-T SECONDS` | Close the picker and exit 4 when nothing is picked in time (default 600). |

Copies get the name of the picked file; when that name exists in the
destination, `-2`, `-3`, and so on are added before the extension. Folders
picked as items are copied with their contents. The output lists guest paths:

```sh
$ termios files -m -t pdf --to ~/papers
{"files":["/root/papers/report.pdf","/root/papers/notes.pdf"]}
$ termios files --in-place
{"files":["/mnt/todo.txt"],"mounts":["todo.txt"]}
```

`-d` prints the mount as `termios mounts list` describes it. A program that
saves a single mounted file by writing a new file and renaming it over the old
one replaces the mount in the guest and leaves the original file unchanged, so
mount the containing folder for such programs.

| Status | Meaning |
|---|---|
| 0 | Files copied or mounted. |
| 1 | The picker was cancelled, or a file could not be copied or mounted. |
| 2 | Usage error, a destination that is not a directory, or a mount point that cannot be used. |
| 3 | Termios was not in the foreground. |
| 4 | Nothing was picked within `-T SECONDS`. |
| 6 | Another command is showing a sheet or alert. |

## termios mounts

```sh
termios mounts [list]
termios mounts remove NAME
termios mounts refresh
```

`list` prints every mount from the Files app as `{"mounts":[...]}`, each with
these keys:

| Key | Value |
|---|---|
| `name` | Name used by `remove`. |
| `display_name` | Name of the folder or file in the Files app. |
| `host_path` | Location of the folder or file on the device. |
| `path` | Mount point in the guest. |
| `kind` | `folder` or `file`. |
| `read_only` | Whether the mount is read-only. |
| `mounted` | Whether it is available now. |
| `stale` | Whether iOS reported the bookmark as stale in this launch; Termios replaced it. |
| `error` | Why the mount is not available, or `null`. |
| `builtin` | `true` for the shared folder, which cannot be removed; `false` for the others. |

`remove` takes a name or a mount point and prints `{"removed":"NAME"}`; an
unknown name exits 2. `refresh` resolves every bookmark again, mounts what can
be reached, including the shared folder, and prints the list; it exits 1 when
a mount still has an error. Removing the shared folder exits 2.

## termios export

```sh
termios export [--to-files] [-T SECONDS] FILE...
```

Presents the document picker in export mode so the user can save copies of
the files anywhere the Files app reaches, including iCloud Drive and external
drives. Each file is copied through the guest filesystem to a temporary file,
which is removed when the picker closes. `--to-files` names the Files app as
the destination; it is the only one, so the option may be left out. On success the command prints
`{"files":[...],"saved":[...]}` with the guest paths and the saved names, and
exits 0; it exits 1 when the picker is cancelled, 2 for a missing or unreadable
file, 3 when Termios was not in the foreground, 4 after `-T SECONDS`
(default 600), and 6 while another command shows a sheet.

```sh
tar czf /tmp/site.tgz site && termios export /tmp/site.tgz
```

## termios quicklook

```sh
termios quicklook [-T SECONDS] FILE...
```

Shows the files with Quick Look, one after another, and returns when the
preview is closed. Quick Look shows images, PDFs, text, audio, video, Office
and iWork documents, 3D models, and other types iOS recognises. Files in the
guest filesystem are copied to a temporary file first, and the copy is removed
afterwards; a copy of a text file without an extension is named with `.txt` so
Quick Look shows it as text. A file in a mounted folder is shown in place.

Web pages
(`.html`, `.htm`, `.shtml`, `.shtm`, `.xhtml`, `.xht`, `.xhtm`), SVG images
(`.svg`, `.svgz`), web archives (`.webarchive`, `.mht`, `.mhtml`), and files
with any other extension that iOS takes for one of these types are copied and
shown as their source text: Quick Look would render them as web content, which can load
remote resources with no permission prompt. To see such a page rendered, serve
it from the guest and open it with
[`termios preview`](guest-commands/web.md#termios-preview), for example
`termios preview http://127.0.0.1:8000/page.html`, which asks before loading
from other hosts.

`termios quicklook`
exits 0 when the preview is closed, 1 when Quick Look cannot show any of the
files, 2 for a missing file, 3 when Termios was not in the foreground, 4
after `-T SECONDS` (default 600), and 6 while another command shows a sheet.

## The Inbox

Termios is listed in the Open in menu and offers Open in Termios or Copy to
Termios in the share sheet for any file. It registers as an alternate handler, so apps that own a
file type keep precedence. A file sent this way, or dragged from another app
and dropped on the terminal, is copied into
`~/Inbox` of the user the terminal logs in as (`root` unless the launch command
in Settings logs in as another user). The directory is created when the first
file arrives, the file keeps its name with `-2`, `-3`, and so on added when the
name is taken, and its owner is that user. A notice at the top of the screen
shows the guest path; tapping it copies the path. Nothing is typed into the
running program.

Text dropped on the terminal is pasted, as with the Paste command. Programs
that turn on bracketed paste mode, such as many editors and recent versions of
bash and zsh, receive it as one paste. Others, BusyBox ash among them, receive
it as typed input, so each line of a multi-line drop runs when it arrives.

The `termios://` URL scheme carries only the callbacks that `termios shortcut`
waits for. It does not accept files, text, or commands, because any web page or
app can open such a URL. Content comes into the guest only through ways in
which the user chose Termios in iOS: Open in, Copy to Termios, drag and drop,
the document picker, and the clipboard.

Termios opens documents in place: a file sent from the Files app or a file
provider is read where it is, under file coordination, and copied into
`~/Inbox`; Termios never changes or removes the original. Files that iOS
copies for the app first, such as mail attachments, land in the shared
folder's `Inbox` folder and are removed once they are imported. A copy that
could not be imported, for example while Linux was not running, stays there
for 7 days and is then deleted. Termios records each copy it leaves and
deletes only those, and only while each is unchanged; files that the user,
the Files app or a guest program put in that `Inbox` folder are never
deleted. iOS may still refuse to let other apps write into that folder.
Tapping a file in the shared folder in the Files app and choosing Termios
copies the file into `~/Inbox` as well, although the guest already has it in
`/mnt/Termios`.

### The Inbox hook

With **Run the Inbox Hook** on (Settings > Inbox Hook; off by default, and
guest programs cannot turn it on), Termios runs a program of the user's for
each file or folder that arrives in `~/Inbox` this way: `~/bin/termios-inbox-hook`,
or Termux's `~/bin/termux-file-editor` when that is missing, whichever is
first a file with an execute bit. With neither, nothing runs. In Termux
`termux-file-editor` is often a link to an editor such as `nano` or `vim`;
here it runs with no terminal like any hook, so an editor waits for input it
never gets until it is stopped after 60 seconds.

- **Argument.** The hook gets one argument, the guest path the item landed
  at, for example `/root/Inbox/report-2.pdf`, under the name the Inbox gave
  it. The path is an entry of the argument vector: no shell reads it and
  nothing is typed into a terminal, so quotes, `$`, `;`, or spaces in a
  file's name stay part of the name. The argument always starts with `/`, so a name
  that starts with `-` is never taken as an option. The same path is in the
  environment variable `TERMIOS_INBOX_FILE`. A folder counts as one item, its
  path the argument. An item whose name holds a line break gets no run, so
  hooks that read paths line by line never see one split; the notice says
  so. Other characters are kept as the sending app named the file, control
  and bidirectional formatting characters included; only the notice and
  `events.log` show them as spaces.
- **User and environment.** The hook runs as the user the terminal logs in
  as, in that user's home directory, with `HOME`, `USER`, `LOGNAME`,
  `PATH` (with `~/bin` first), `SHELL=/bin/sh`, `LANG=C.UTF-8`,
  `TERM=dumb`, and `TZ`, but with no terminal: standard input is `/dev/null`.
  A hook that is a script names its interpreter on its `#!` line.
- **Output.** Standard output and error go to the session journal's
  `events.log` (`/run/termios/events.log` in the guest), one `inbox-hook`
  line per run with the arrived path, the exit status, the time, and the
  first 300 characters of output, line breaks flattened; the log is capped at
  256 KiB (see [BACKGROUND.md](BACKGROUND.md#events)). Output past 4 KiB is
  not kept. A hook that needs its full output writes it to a file itself.
- **Limits.** One hook runs at a time, in the order the items arrived. At
  most 16 wait; an item that arrives while 16 wait gets no run, and the
  notice and `events.log` say so. A hook still running after 60 seconds is
  stopped with `SIGKILL`, together with the programs it started in its
  process group. A hook that ends by itself leaves programs it started in
  the background running, as a shell script does; the next hook runs at
  most a second later (output those programs write after that is not kept). iOS may suspend Termios in the background, which pauses the
  hook with everything else; time suspended counts toward the 60 seconds.
- **When it does not run.** Nothing runs while Linux is not running (the
  items are not imported then either), in safe mode, or once the setting is
  turned off, also for items that were already waiting.
- **Notices.** The import notice says that the hook will run; when each run
  ends, a notice names the hook, the file, and how the run ended (`exit 0`,
  `stopped after 60 s`), and a new notice takes the place of the one shown.

The arriving file comes from another app, so a hook should treat its content
and name as untrusted, as any program reading a downloaded file does.

A minimal hook that files PDFs into `~/Documents`:

```sh
#!/bin/sh
case "$1" in
*.pdf) mkdir -p "$HOME/Documents" && mv -- "$1" "$HOME/Documents/" ;;
esac
```

## Updating Termios

The Linux systems are stored in the app group container, in the folder
`roots`, one folder per system (`roots/default` for the built-in one). The
app's settings and the shared folder are in the app's own container.
Installing a newer build over the app keeps both containers, so an update
keeps the settings and every Linux system as they were. At launch the app
unpacks the built-in system only when `roots` is empty.

An update writes Termios's own helper files (the overlay,
`app/RootfsPatch.bundle`) at the next launch when its overlay version is
higher than the one recorded in `/ish/overlay-version`:

- in `/usr/local/bin`: `termios-bus`, `termios-bus-build`, `termios-jit`,
  `termios-job`, `termios-jobd`, `termios-keep`, `termios-service`,
  `termios-session`, `termios-setup`, `termios-ssh-agent`, and `termios-sshd`;
- the folders `/usr/local/share/termios/setup`, `/usr/local/share/termios-bus`,
  `/usr/local/lib/termios-jit`, and `/usr/local/src/termios-bus`, and the file
  `/usr/local/include/termios_bus.h`;
- `/etc/profile.d/termios-setup.sh` and `/etc/profile.d/termios-terminal.sh`;
- `/lib/fetch-polyfill.js` and `/lib/wasm-polyfill.js`;
- `/etc/motd` and `/etc/resolv.conf`.

Edits to these files are replaced at such an update; an update with the
same overlay version keeps them. `/etc/resolv.conf` is also written again
at every launch from the device's DNS servers, so an edit to it lasts until
the next launch.

When some of the files cannot be written, for example
because a folder on their path was replaced by a file, or something other
than a regular file is at their place (a link, a FIFO, or a folder, which are
left as they are), the new version is not recorded: `/ish/overlay-pending` lists the files that failed, and each
later launch writes only those again until all are written. Files written
at the first attempt, and edited since, are left alone. A launch that
writes `/ish/overlay-version` or `/ish/overlay-pending` puts a regular file
in place of anything else it finds there.

The `termios` command files and the clipboard helpers in `/usr/local/bin` are written at
every launch, as
[The Linux system](manual/linux.md#device-backups) describes. Nothing else
in the Linux systems is written by an update.

The Linux systems are lost when the app is deleted, which deletes both
containers, and when a build is installed under another signing identity:
another Apple ID or developer account, or a tool that gives the app another
bundle identifier or app group. iOS then installs a second app with empty
containers next to the first. An expired signature keeps the files.

The `Update tests` workflow (`.github/workflows/update-tests.yml`) checks
this in the iOS simulator: it installs the tested build over an older one,
then over itself, then a copy with a higher overlay version, and then one whose
files partly cannot be written, which it relaunches. Each time it compares the
files prepared in the guest with a manifest written before, and checks what
became of an edited `/etc/motd`.

## The whole guest filesystem in the Files app

The Files app shows the shared folder, not the guest's own filesystem (`/`,
`/root`, `/etc`, and the rest). Showing that needs a File Provider extension.
The sources still carry the one from iSH (`app/FileProvider`), but the app
does not build or embed it, for these reasons:

- It no longer builds against the guest filesystem: it uses a metadata
  interface (`struct fakefs_mount`) that the filesystem code has since
  replaced with `struct fakefs_db`.
- It would run in its own process and change the root filesystem and its
  metadata database while the guest runs. The guest's kernel keeps that
  database's state in memory and does not expect another process to rename,
  create, or delete files under it, so a file changed from the Files app at
  the wrong moment could leave the guest with wrong owners and modes, or a
  damaged database. A safe version needs a way, inside the filesystem code,
  for a second process to read the metadata, and to hand writes to the
  running guest.
- It would show the host links that mounts leave in the root filesystem, and
  follow them to picked folders and the shared folder.
- An extension is a second signed bundle: it needs its own bundle identifier,
  the app group of the app, and its own provisioning. SideStore and AltStore
  register one more App ID for it, which counts against the ten App IDs a
  free developer account may register in seven days, and LiveContainer does
  not run app extensions at all. The IPA workflow signs nothing, so every
  installer would have to sign the extension correctly.
- The extension uses `NSFileProviderExtension`, the non-replicated API. iOS
  still supports it; Apple's newer `NSFileProviderReplicatedExtension`
  (iOS 16 and later) is the better base for a new one.

The planned route is a read-only provider first, built on a metadata reader
that the filesystem code offers for that purpose, behind a build setting that
is off by default. Until then, the shared folder and folders mounted from the
Files app are the ways to work on guest files from other apps.

## mount -t ios

The older `mount -t ios SOURCE POINT` and `mount -t ios-unsafe` commands are
refused with `EPERM` when a guest program runs them: they presented a folder
picker that did not say which program had asked. Mount folders from the Mounts
screen, described above.
