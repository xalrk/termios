# Developer mode

With developer mode, a session on the phone can change and test the parts of
Termios that live as files, without rebuilding and reinstalling the app. These
parts are the app's own guest scripts, which run in Linux inside the app (the
`termios` command, `termios setup` and its profiles, the self-test, the profile
scripts, `termios keep`, the job spool, and the other tools the app installs),
and the terminal page (the HTML, JavaScript, and CSS the terminal is drawn
with).

Developer mode is off by default and is meant for working on Termios itself.

## What turning it on means

There are two switches, in **Settings > Permissions > Developer Mode**. Each
asks for a confirmation and then Face ID, Touch ID, or the passcode before it
turns on, as raising a permission to Always does.

Turning either switch off needs nothing, and keeps no copy of the edits: the
next launch, which iOS may start on its own after the app was in the background,
puts the bundled copies back. To keep the edits, run `termios dev export` first,
or turn the switch on again before that launch.

| Switch | What it changes | Risk |
|---|---|---|
| **Developer Mode** | Launches keep edits to the app's own guest files instead of putting the bundled copies back, and the `termios dev` commands work. | Low: the files are guest scripts that any Linux program could already change; developer mode only stops the app from replacing them on an update. |
| **Terminal Page from the Guest** | Terminals load their page from `/usr/local/share/termios/terminal` instead of from the app. Works only while Developer Mode is on. | High: any Linux program can change that folder, and the page sees everything the terminal shows and can type into the terminal. |

While developer mode is on, every terminal screen shows an orange **DEV**
marker in its top right corner (**DEV · PAGE FROM GUEST** while the terminal
page comes from the guest). The marker belongs to the app, outside the page,
so a page cannot hide it.

Safe mode (the switch in the permission settings that refuses almost every
request from Linux programs) turns developer mode off for as long as safe mode
is on: open terminals load the bundled page again at once, and `termios dev`
answers "off". A self-test launch in the simulator does the same. Neither
destroys work: edited files stay as they are until a launch outside safe mode.

No Linux program can turn developer mode or the page switch on. With
developer mode off, for whatever reason, `termios dev status` prints
`developer mode: off`, and every other `termios dev` action exits with status 1
and changes nothing.

## Guest scripts

### Which files

Most of the app's guest files come from the overlay, `app/RootfsPatch.bundle`,
the set of files the app installs into the Linux filesystem. Its manifest lists
each file and its guest path (`termios setup`, the profiles, `termios keep`,
`termios job`, `termios jobd`, `termios service`, the host bus client,
`/etc/motd`, and the profile scripts in `/etc/profile.d`). The app writes the
other four at every launch:

| Guest path | Made from |
|---|---|
| `/usr/local/bin/termios` | generated from `app/TermiosDispatch.h` and the subcommand table in `app/GuestCommands.m` |
| `/usr/local/share/termios/selftest.sh` | `app/termios-selftest.sh` |
| `/usr/local/share/termios/termux-compat.sh` | `app/termux-compat.sh` |
| `/usr/local/share/termios/clipboard.sh` | `app/termios-clipboard.sh` |

`/etc/resolv.conf` is in the overlay but is left out: the app writes it at
every launch from the phone's network settings.

### What a launch does

| Developer mode | A file the user edited | A file the user did not edit |
|---|---|---|
| Off, and never on | Replaced by the bundled copy when the app's manifest is newer, as without developer mode. | The same. |
| On | Kept, at every launch and when an update brings a newer manifest. When an update kept edited files, a line on the terminal screen says how many. | Updated as usual. |
| Turned off | Restored to the bundled copy at the next launch, once, with one line on the terminal screen saying how many. After that, as "off, and never on". | Updated as usual. |

A file counts as edited when it differs from the bundled copy and from what
the app itself last wrote there (or had bundled when developer mode was
turned on), so an update of the app still updates files nobody touched. Deleted
files count as edited too, and so does a link or directory in a file's place.
When it compares, developer mode never follows a link or reads a large file.

A newer manifest counts as installed only when every file the launch had to
write was written, as without developer mode
([Updating Termios](FILES.md#updating-termios)); a kept edit counts as written.

Restoring at the next launch covers every edited file, including one edited
before developer mode was turned on. A file that cannot be restored (because a
directory is in its place, for example) is tried again at the next launches,
three in all. After that, the line on the terminal screen names the file, and
the app leaves it alone.

### Commands

| Command | What it does |
|---|---|
| `termios dev status` | Says whether developer mode is on and where the terminal page comes from, and lists the edited files (`edited`, `deleted`, `replaced`) and the terminal page files that differ from the app's. |
| `termios dev diff FILE` | A unified diff from the bundled copy to the guest file, made by the guest's `diff`. Exit status 0: no difference, 1: differences. |
| `termios dev reset FILE...` | Puts the bundled copy back over each file. |
| `termios dev reset --all` | Puts back every edited file. |
| `termios dev export DIRECTORY` | Writes every edited file, and every terminal page file that differs from the app's, into DIRECTORY in the repository's layout. |
| `termios dev bundled FILE` | Prints the bundled copy. |

FILE is a guest path (`/usr/local/bin/termios-keep`) or a file name that only
one of the files has (`termios-keep`). `termios dev status` lists the edited
files.

`termios dev export` writes a file to its source in the repository (for
example `/usr/local/share/termios/setup/profiles/node.sh` to
`tools/setup/profiles/node.sh`) and to its copy in
`app/RootfsPatch.bundle/files`, so `python3 -I tools/setup/sync-overlay.py
--check` still passes. Files kept only in the bundle are written there. The
`termios` command is written to `generated/usr/local/bin/termios`, because it
is generated from `app/TermiosDispatch.h`: carry a change to it over by hand.
Terminal page files go to `app/terminal/`.

### A session

```sh
apk add git
git clone https://github.com/xalrk/termios ~/termios
vi /usr/local/share/termios/setup/profiles/node.sh   # edit the installed copy
termios setup node                                     # try it
termios dev diff node.sh                               # review
termios dev export ~/termios                           # copy into the clone
cd ~/termios && git diff && git commit -a              # commit from the guest
termios dev reset node.sh                              # back to the app's copy
```

An overlay change still needs the manifest version raised by one before it
reaches other installations (see `tools/setup/sync-overlay.py`).

If an edit breaks the `termios` command itself, `termios-dev` is the same
command under its own name: `termios-dev reset termios`.

## Terminal page

### Setting it up

```sh
termios dev frontend init     # copy the app's page into /usr/local/share/termios/terminal
vi /usr/local/share/termios/terminal/xterm-term-bridge.js
termios dev frontend reload   # read the folder again and reload every terminal
```

Then turn on **Settings > Permissions > Terminal Page from the Guest**. Each
terminal reloads its page and replays its recent output.

`termios dev frontend init` copies the files of the active renderer
(`xterm-term.html`, `term.css`, `xterm-term-bridge.js`, and `xterm-vendor/`;
with the Ghostty renderer, `term.html`, `term.js`, `ghostty-web.js`, and
`ghostty-vt.wasm`) and leaves files already there alone. The fonts are not
copied: the page gets them from the app by name. `termios dev frontend
status` says which page is in use, and `termios dev frontend off` goes back
to the bundled page.

`termios dev frontend reload` is the way to see changes: the app reads the
folder once and serves that copy until the next reload.

### How the page is served

The page is loaded from `termios-dev://terminal/` and served by the app from
its copy of the folder, read through the guest's file system (a link in the
folder is skipped). A name the folder does not have is answered from the
app's own terminal files when it is one of them (the fonts, the vendored
xterm.js files), and with "not found" otherwise. No other file of the app can
be read through `termios-dev://`.

- The page gets the same message handlers as the bundled page and no others:
  the same web view setup is used for both.
- Every response carries a Content-Security-Policy that allows scripts,
  styles, fonts, and requests only from `termios-dev:`, so the page cannot load
  anything from the network, open frames, or start workers.
- The page may navigate only to other pages of its folder.
- Clipboard, notification, and link requests from the page pass through the
  same permission checks as those from terminal output.

### When the page does not load

If the folder or its page is missing, the load fails, or the page does not
report loading within 5 seconds, the terminal loads the bundled page instead,
and a line on the screen says why. The page from the guest is not tried
again until `termios dev frontend reload` or until the switch is turned off
and on.

You can always leave a page that loads but does not work, without using the page
itself:

- tap the **DEV** marker and choose **Use the Bundled Terminal Page**, or
- open **Settings > Permissions** and tap **Use the Bundled Terminal Page**.

Both are drawn by the app outside the page and work whatever the page does.

## Limits

- The diff uses the guest's `diff` (busybox in a new installation).
- `termios dev export` writes through the guest's file system with the
  caller's permissions; it creates missing directories.
- Changes to the app's native code still need a rebuild.
