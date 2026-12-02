# Files

Termios keeps the Linux guest in its own filesystem inside the app container.
These are the ways files move between iOS and the guest filesystem:

| Direction | Way | Result |
|---|---|---|
| Into the guest | A folder mounted from the Files app | The folder itself, read and written in place |
| Into the guest | `termios files` | Copies of picked files, or a mounted folder |
| Into the guest | `termios pick` | Copies of photos and videos from the photo library (see [guest commands](GUEST_COMMANDS.md#termios-pick)) |
| Into the guest | Open in, Copy to Termios, drag and drop | Copies in `~/Inbox` |
| Into the guest | `/dev/clipboard` | Text |
| Out of the guest | A mounted folder | Files written there are in the Files app at once |
| Out of the guest | `termios export` | Copies saved where the user picks in the Files app |
| Out of the guest | `termios share`, `termios open-in` | Copies handed to another app (see [guest commands](GUEST_COMMANDS.md)) |

`termios quicklook` shows a guest file with Quick Look without moving it.

## Mounting folders

A folder from any location the Files app can reach can be mounted into the
guest: On My iPhone, iCloud Drive, a USB or SD drive, an SMB server or a third
party provider. Mount one in either of these ways:

- Settings (the gear button) > Mounts > `+`, then pick the folder.
- In the terminal, `termios files -d`, which prints where the folder appeared:

```sh
$ termios files -d
{"display_name":"Projects","error":null,"host_path":"/private/var/mobile/Library/Mobile Documents/com~apple~CloudDocs/Projects","kind":"folder","mounted":true,"name":"Projects","path":"/mnt/Projects","read_only":false,"stale":false}
```

The folder appears at `/mnt/NAME`, where `NAME` is the folder's name with
characters other than letters, digits, `.`, `_` and `-` replaced by `-`. When
`/mnt/NAME` is taken, `-2`, `-3` and so on are added. `termios files -d --at
PATH` mounts the folder at another path instead, such as `~/src`. That path
must not exist yet or must be an empty directory, its parent must exist, and it
must not be inside another mount or contain one. A mount is never placed over
guest files: a mount point that holds files is refused.

A mount point is an ASCII path: the device's storage treats differently
encoded spellings of the same accented name as one name, which would let a
program reach a mounted folder under a spelling the mount table does not
know. Default mount points keep to ASCII by replacing other characters.

A program chooses the mount point, so where it may be is limited:

- below `/mnt`, `/media`, `/root` or the home directory of the user running
  the command: allowed;
- at `/` or at or below `/etc`, `/bin`, `/sbin`, `/usr`, `/lib`, `/lib64`,
  `/proc`, `/dev`, `/run`, `/tmp`, `/sys`, `/var` or `/boot`: never;
- anywhere else, such as `/srv/data` or `/home` itself: only after the user
  confirms a warning that names the exact path, because programs that use
  that path then see the picked folder instead.

The same rules apply when mounts are restored at launch; a mount made before
these rules at a path that now needs confirmation is reported as unavailable
until it is mounted again. `--ro` mounts the folder
read-only: creating, writing, deleting, renaming and `chmod` through the mount
fail with `EROFS`, for root as well (see the table below for the exceptions).

Termios keeps a security-scoped bookmark for each mount in its preferences
and mounts every folder again at the next launch, also after an app update.
The app keeps access to the folder for as long as it stays mounted. When iOS
reports a bookmark as stale, for example after the folder was moved or
renamed, Termios replaces it with a new one and keeps the mount. A folder that
cannot be reached at launch, such as one on a drive that is not connected,
stays in the list with the reason, in the Mounts screen and in
`termios mounts list`; `termios mounts refresh` tries again without a restart.

Selecting a mount in the Mounts screen shows its Linux path, the folder, its
location on the device and whether it is available, and offers a read-only
switch that takes effect at once, Refresh, Copy Linux Path and Remove.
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
Drives formatted as FAT32 or exFAT do not store symbolic links, hard links or
Unix permissions in the way APFS does, and treat names that differ only in
case as the same file.

### Other providers

Some file providers do not let a folder be picked, and some provide files only
when an app opens them through iOS file coordination. Mounted folders are read
and written with plain system calls, so files from such providers may appear
empty or missing in the guest. Copy those files in with `termios files`
instead, which receives a complete copy from iOS.

## Behaviour of mounted folders

A mounted folder is read and written directly, so other apps see changes at
once. Linux metadata that the folder cannot hold is kept in the guest
filesystem's metadata database, keyed by path:

| Property | Behaviour |
|---|---|
| Owner and group | Files appear as owned by root. `chown` works in the guest and is not visible to other apps. |
| Permission bits | New files get the mode the program asks for. Files created by other apps appear as `755` when they are executable and `644` otherwise, and folders as `755`; on a read-only mount without the write bits. `chmod` works in the guest and is not visible to other apps. |
| Renames and deletions in other apps | A mode or owner set in the guest stays with the old name. A file renamed outside the guest gets the default mode again, and a new file created later under an old name gets that name's old mode. |
| Symbolic links | Links created in the guest work in the guest; other apps see a regular file that contains the link target. Links created by other apps are links in the guest, and the guest resolves their targets in its own filesystem: a target outside the mounted folder, absolute or through `..`, never reaches other files of the device. |
| Hard links | Work, and are visible to other apps. |
| Case | Follows the volume that holds the folder. FAT32, exFAT and case-insensitive APFS drives treat names that differ only in case as one file. |
| Timestamps | Modification times set in the guest reach the file, with nanoseconds. |
| Locks | `flock` locks are real locks on the file, also against other apps that use `flock`. POSIX record locks (`fcntl`) apply only between guest processes. |
| Renames across the mount boundary | `rename` and `link` between a mount and the rest of the guest, or another mount, fail with `EXDEV`, as across file systems on Linux; `mv` then copies. A host link in the folder therefore never moves into the rest of the guest's tree. Renaming or removing a mount point, or renaming a directory that contains one, fails with `EBUSY`. |
| Read-only mounts | Creating, writing, deleting, renaming, `chmod`, `chown` (also through a descriptor), setting times and making hard links to files on the mount fail with `EROFS`. Switching a mount to read-only applies to files opened afterwards: descriptors and shared mappings already open for writing keep working until closed. |

`tests/mounts/run-mounts.sh` checks this behaviour on Linux with the same
filesystem code, and the "Mount tests" workflow runs it on every change to the
filesystem; its summary lists each result.

### Git repositories on mounted folders

Git works in a mounted folder: clone, commit, branch, checkout, `gc` and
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
folder or one level down, whose `.git` is a folder and not a link, asks for
confirmation, and then writes the `core`
settings into each repository's `.git/config` and the repositories' guest
paths to `safe.directory` in the caller's `~/.gitconfig`. `--git` cannot be
combined with `--ro`, which leaves the folder unchanged. The output gains a
`git` member with `repositories`, `settings` and `applied`. For a repository
cloned later, set the same values with `git config`.

## Limits

- At most 32 folders and files can be mounted at once.
- Guest metadata for files in a mounted folder is matched to the host file by
  device, inode, birth time, size and modification time. A file renamed by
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
and writing large files is as fast as in the guest filesystem; operations on
many small files, such as `git status` in a large repository, a package
install or a build, cost more there, and much more on iCloud Drive or a
network share. Keep source code in a mounted folder and put build output,
dependency trees (`node_modules`, `target`, `.venv`) and caches in the guest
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
destination, `-2`, `-3` and so on are added before the extension. Folders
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

`remove` takes a name or a mount point and prints `{"removed":"NAME"}`; an
unknown name exits 2. `refresh` resolves every bookmark again, mounts what can
be reached and prints the list; it exits 1 when a mount still has an error.

## termios export

```sh
termios export [--to-files] [-T SECONDS] FILE...
```

Presents the document picker in export mode so the user can save copies of
the files anywhere the Files app reaches, including iCloud Drive and external
drives. Each file is copied through the guest filesystem to a temporary file,
which is removed when the picker closes. `--to-files` names this destination,
the only one, and may be left out. On success the command prints
`{"files":[...],"saved":[...]}` with the guest paths and the saved names, and
exits 0; it exits 1 when the picker is cancelled, 2 for a missing or unreadable
file, 3 when Termios was not in the foreground, 4 after `-T SECONDS`
(default 600) and 6 while another command shows a sheet.

```sh
tar czf /tmp/site.tgz site && termios export /tmp/site.tgz
```

## termios quicklook

```sh
termios quicklook [-T SECONDS] FILE...
```

Shows the files with Quick Look, one after another, and returns when the
preview is closed. Quick Look shows images, PDFs, text, audio, video, Office
and iWork documents, 3D models and other types iOS recognises. Files in the
guest filesystem are copied to a temporary file first and removed afterwards;
a copy of a text file without an extension is named with `.txt` so Quick Look
shows it as text. Files in a mounted folder are shown in place. The command
exits 0 when the preview is closed, 1 when Quick Look cannot show any of the
files, 2 for a missing file, 3 when Termios was not in the foreground, 4
after `-T SECONDS` (default 600) and 6 while another command shows a sheet.

## The Inbox

Termios is listed in the Open in menu and offers Copy to Termios in the share
sheet for any file. It registers as an alternate handler, so apps that own a
file type keep precedence. A file sent this way, or dragged from another app
and dropped on the terminal, is copied into
`~/Inbox` of the user the terminal logs in as (`root` unless the launch command
in Settings logs in as another user). The directory is created when the first
file arrives, the file keeps its name with `-2`, `-3` and so on added when the
name is taken, and its owner is that user. A notice at the top of the screen
shows the guest path; tapping it copies the path. Nothing is typed into the
running program.

Text dropped on the terminal is pasted, as with the Paste command. Programs
that turn on bracketed paste mode, such as many editors and recent versions of
bash and zsh, receive it as one paste. Others, BusyBox ash among them, receive
it as typed input, so each line of a multi-line drop runs when it arrives.

The `termios://` URL scheme carries only the callbacks that `termios shortcut`
waits for. It does not accept files, text or commands, because any web page or
app can open such a URL. Content comes into the guest only through ways in
which the user chose Termios in iOS: Open in, Copy to Termios, drag and drop,
the document picker and the clipboard.

The app's Documents folder is not shown in the Files app. It holds themes and,
after Export container (in the same advanced section), a copy of the root
filesystems, and is
visible through file sharing in Finder or the Apple Devices app on a computer
connected to the device.

## mount -t ios

The older `mount -t ios SOURCE POINT` command also presents a folder picker
and mounts the result at `POINT`. Every file operation on such a mount goes
through iOS file coordination, which lets file providers fetch files on demand
but makes each operation much slower. Use mounts from the Files app, described
above, for regular work.
