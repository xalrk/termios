# Files in and out

Part of the [Termios manual](README.md). [Files](../FILES.md) is the
reference for the commands below. The mount behaviour is tested on Linux with
the same filesystem code.

The guest filesystem is private to Termios: other apps cannot see it, and it
is not shown in the Files app. One folder is shared: the Files app shows it as
On My iPhone > Termios, and Linux programs find it at `/mnt/Termios` (with the
link `~/Termios`). Files cross the boundary in these ways:

| To do this | Use |
|---|---|
| Hand files back and forth without picking anything | The shared folder, `/mnt/Termios`. |
| Work on a folder that other apps also use | Mount it from the Files app. |
| Bring in a copy of a file | `termios files`, or send it to Termios from another app (it lands in `~/Inbox`). |
| Bring in photos or videos | `termios pick`. |
| Save a copy of a file outside Termios | `termios export`, or write it into a mounted folder. |
| Give a file to another app | `termios share` or `termios open-in`. |
| Look at a file | `termios quicklook`. |
| Move text | The clipboard. |

## The shared folder

Anything saved to On My iPhone > Termios, from the Files app or with another
app's Save to Files, is in `/mnt/Termios` at once, and anything written there
in the guest shows up in the Files app. The folder is mounted (made visible in
the guest) at every launch and listed first in Settings > Mounts and
`termios mounts`, where it can be made read-only but not removed. See
[The shared folder](../FILES.md#the-shared-folder) for the details, including
what happens when `/mnt/Termios` already held files.

## Folders from the Files app

Any folder the Files app can reach can be mounted into the guest: On My
iPhone, iCloud Drive, a USB or SD drive, an SMB server (a network share), or
another provider's folder. Either open Settings > Mounts and tap **+**, or run:

```sh
termios files -d
```

Pick the folder; it appears at `/mnt/NAME`, where `NAME` is the folder's name
with unusual characters replaced by `-`, and the command prints where it is.
`termios files -d --at ~/src` mounts the folder at another directory, which
has to be empty or new; `--ro` mounts it read-only.

The folder itself is mounted, not a copy: what a program writes there is in
the Files app at once, and changes made by other apps are visible in the
guest. Termios mounts every folder again at each launch, also after an app
update. A folder that cannot be reached, such as one on a drive that is not
connected, stays in the list with the reason.

```sh
termios mounts                # list the mounts, with any errors
termios mounts refresh        # try again, for example after reconnecting a drive
termios mounts remove NAME    # unmount; the folder's files are not touched
```

Swiping a row in Settings > Mounts also removes a mount. Up to 32 folders and
files can be mounted at once. Linux programs cannot mount host folders
themselves: `mount -t ios` and `mount -t real` fail with "Operation not
permitted", so a folder reaches Linux only when it is picked here. Folders
of another computer can be mounted over SSH with `sshfs`
([Networking](linux.md#networking)).

Things to know:

- **iCloud Drive.** Files that are not downloaded to the phone may be missing
  or fail to read. In the Files app, choose **Download** or **Keep
  Downloaded** for the folder first.
- **External drives.** FAT32 and exFAT drives store no symbolic links or
  Unix permissions, and ignore the case of names.
- **Other providers.** Some providers deliver files only when an app asks iOS
  in a particular way; their files may look empty in the guest. Copy such
  files in with `termios files` instead.
- **Permissions and links.** `chmod`, `chown`, and symbolic links made in the
  guest work for Linux programs but are not seen by other apps. Files created
  by other apps appear with mode `755` when executable and `644` otherwise.
- **Git.** Git works in a mounted folder. If another Git app uses the same
  repository, mount the folder with `termios files -d --git`, which offers
  to set `core.fileMode`, `core.symlinks`, and the other settings that stop
  either side reporting every file as changed (see
  [Git repositories on mounted folders](../FILES.md#git-repositories-on-mounted-folders)).

### Working in a mounted folder

Every file operation on a mounted folder goes through iOS, so commands that
touch many small files (`git status` in a large repository, `npm install`, a
build) are slower there, and much slower on iCloud Drive or a network share.
Keep the source in the mounted folder and the build output, `node_modules`,
virtual environments, and caches in the guest filesystem, such as `~/build`.

## Copying files in

```sh
termios files                          # pick one file, copied to the current directory
termios files -m -t pdf --to ~/papers  # several PDF files into ~/papers
termios pick -n 5 ~/photos             # up to five photos from the photo library
```

`termios files` shows the Files app's picker and prints the guest paths of
the copies as JSON. A name that already exists gets `-2`, `-3`, and so on.
`--in-place` mounts a single picked file instead of copying it; mount the
folder instead for programs that save by replacing the file.

## The Inbox

Termios appears in the **Open in** menu and as **Copy to Termios** in the
share sheet of other apps, and accepts files and folders dragged onto the
terminal (on iPad, or with drag and drop between apps on iPhone). Each file
is copied into `~/Inbox` of the user the terminal logs in as, keeping its name
or adding `-2`, `-3`, and so on. A notice at the top of the screen shows where
the file went; tapping the notice copies the path. Nothing is typed into the
running program. Dropped text is pasted, with the same question as other
pastes when it holds several lines.

## Copying files out

```sh
termios export report.pdf                      # save a copy where you choose in Files
tar czf /tmp/site.tgz site && termios export /tmp/site.tgz
termios share -t "Build log" build.log         # the share sheet: Mail, Messages, AirDrop...
termios open-in app.ipa                        # hand a copy to one app
termios quicklook diagram.png notes.md         # preview without moving anything
```

`termios export` shows the Files app's picker in save mode, so the copy can
go anywhere the Files app reaches. `termios share` with no file name shares
text from a pipe: `git diff | termios share`. `termios quicklook` shows
images, PDFs, text, audio, video, Office documents, and 3D models.

**Export container** in the advanced settings saves a copy of every guest
filesystem, keys and stored tokens included, to a place picked in the Files
app; the copy is made in a temporary folder that is deleted afterwards, never
in the shared folder.

## Device backups

iCloud and computer backups of the phone leave the Linux systems out unless
Settings > Filesystems > **Include Linux Files in Device Backups** is on (off
by default), because they hold every key, token, and sign-in programs stored.
The shared folder is backed up as usual. After a restore without the
switch, Termios starts with a fresh Linux system. To keep a copy of a system,
export it as an archive in Settings > Filesystems
([Device backups](linux.md#device-backups)).

## The clipboard

```sh
echo hello > /dev/clipboard     # copy
cat /dev/clipboard              # paste
termios clipboard set "some text"
termios clipboard get
termios clipboard types                          # what is there: text, image/png
termios clipboard get -t image/png -o shot.png   # paste an image
termios clipboard set -t image/png photo.jpg     # copy an image
```

`/dev/clipboard` works on text only. Opening it only for writing never reads
the clipboard, so `>>` replaces the clipboard rather than appending to it.
`termios clipboard` also reads the
clipboard's image as PNG and copies an image file. The command form reports a
refusal as an exit status, which the device cannot. iOS may ask whether
Termios may paste what another app copied.

The usual clipboard commands of other systems, `pbcopy`, `pbpaste`, `xclip`,
`xsel`, `wl-copy`, `wl-paste`, `termux-clipboard-get`, and
`termux-clipboard-set`, are installed in `/usr/local/bin` and use the same
clipboard through `termios clipboard`. Of these, `xclip`, `wl-copy`, and
`wl-paste` also copy and paste images, so a program that pastes a picture by
running one of them works. A real `xclip` or `wl-paste` installed with `apk`
runs instead of these.
