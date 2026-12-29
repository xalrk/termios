# Getting started

Part of the [Termios manual](README.md).

## Installing

Termios is installed by sideloading. Until the first release is out, you
build the app yourself:

1. Run the `IPA build` workflow from the repository's Actions tab, or build
   the `iSH-ARM64` scheme in Xcode (see the [README](../../README.md#building)).
2. Download the `Termios.ipa` artifact. For a first test on a new device,
   take `Termios-probe.ipa` instead: it is the same app with a diagnostic
   program, `native-probe`, which the self-test uses.
3. Install it with a sideloading app such as SideStore or AltStore, which
   signs it with your Apple ID.

The app needs iOS or iPadOS 15.0 or later. With a free Apple ID the signature
lasts seven days and has to be refreshed; the files inside Termios are kept
when it expires. [Installing](../INSTALLING.md) describes release packages and
the update source, which start with the first release.

## Updating Termios

Install the newer build over the installed app, with the same sideloading
app and the same Apple ID; there is no need to delete the app first. An
update keeps everything in the Linux systems and the app's settings: the
home folder, the sign-ins and keys that programs keep there, packages
installed with `apk`, users added and files edited in `/etc`, programs of
your own in `/usr/local/bin`, and settings such as the font size. The
built-in Linux system is unpacked only when the app has none, so an update
never replaces the existing one.

An update replaces only Termios's own helper files, listed in
[Files](../FILES.md#updating-termios), and only when the new build brings a
newer set of them. An edit to `/etc/motd` (the message shown at login) is
then lost; an update that brings no new set keeps the edit.
`/etc/resolv.conf`, the list of name servers, is written again at every launch
from the device's DNS servers, update or not.

The files are lost when the app is deleted, and when a build is installed
under another signing identity: another Apple ID or developer account, or a
tool that gives the app another bundle identifier. In the second case, iOS
installs a second app with empty storage next to the first. An expired
signature keeps the files; the app opens with them again once it is signed
again.

## First launch

On the first launch Termios unpacks the Linux system that is built into the
app, Alpine Linux 3.24.2 for 64-bit ARM, and shows a setup screen before the
first terminal session:

| Field | What it does |
|---|---|
| User name | The user every new session logs in as. Prefilled with `mobile`. Lower-case letters, digits, `-`, and `_`, at most 32 characters, starting with a letter or `_`; `root` and the names the system keeps for itself are refused. |
| Password, twice | The user's Linux password. Termios turns it into a SHA-512 hash on the device and passes only the hash to the Linux system. |
| Use Face ID for sudo | On: `sudo` (which runs one command as administrator) asks for Face ID, Touch ID, or the device passcode. Off: `sudo` asks for the password. Shown only on a device with Face ID or Touch ID. |
| Install | Essentials (the `base` profile, always), Coding agents (`agent-cli` and `node`), Python, Node.js, and the other profiles under **More Tools**. Nothing here is final: any profile can be installed later with `sudo termios setup apply NAME` (`termios setup list` shows them all), and packages can be removed with `sudo apk del`. |

**Set Up** creates the user as a member of the `wheel` group, with
`/home/USER` as its home and BusyBox `ash` as its shell, and opens the first
session as that user. The session first installs the chosen tools and shows
their progress. Without a network connection the user is created anyway; the
tools install at the next session start that has a network connection, and
the session says so.

**Skip** creates no user: sessions log in as `root`, and nothing is
installed. The setup screen does not come back after Set Up or Skip, and it
is never shown for a system imported from an archive or one that was already
set up. **Reset Rootfs** in Settings unpacks a fresh system, which shows the
screen again.

Commands that change the system run as administrator with `sudo`
([Users and administrator commands](linux.md#users-and-administrator-commands)):

```sh
sudo apk add git         # Termios shows "Run as administrator: apk add git"
sudo -i                  # a root shell
```

Try a few commands:

```sh
uname -m                 # aarch64
cat /etc/alpine-release  # 3.24.2
termios version          # the app version and build
termios help             # the phone commands
```

To add software, see [The Linux system](linux.md).

## Setting up for development

`termios setup`, installed with the app, applies profiles: sets of Alpine
packages and settings for a kind of work ([Guest setup](../GUEST_SETUP.md)).
Each login prints a one-line hint until the base profile is applied.

```sh
termios setup base                    # repositories, shell, editor, tmux and Git defaults
termios setup list                    # every profile, and which are applied
termios setup apply python node       # profiles for a language
termios setup apply agent-cli         # what coding-agent tools expect
termios setup doctor agent            # check DNS, HTTPS, the terminal, memory and more
```

The `agent-cli` profile installs what coding-agent command-line tools
expect to find, without installing any of them: `bash`, the GNU tools, Git,
ripgrep, `less`, the OpenSSH client, `curl`, tmux, the ncurses tools,
`inotify-tools`, and `libgcc` and `libstdc++` for native binaries. Add the
`node` profile for tools distributed through npm. `termios setup doctor
agent` checks what those tools rely on: the home and temporary directories,
the terminal and its colours, HTTPS to `api.github.com`, at least 1 GiB of
free memory, file change notifications, and `rg`. Every run prints its plan
and asks once before changing anything; `--dry-run` only prints the plan.

To keep such a tool running between visits, start it with `termios keep`
([Kept programs](background.md#kept-programs)).

## The terminal

The terminal is xterm.js in a web view. It supports 256 colours and true
colour, mouse reporting, bracketed paste (pasted text is marked as such for
the program), window titles, OSC 8 hyperlinks, OSC 133 shell integration
(the shell marks its prompts and command output), and the kitty keyboard
protocol. Scrollback holds 10,000 lines.

A swipe scrolls the scrollback. In a full-screen program (one on the
alternate screen or with mouse reporting on), the swipe goes to the program
as arrow keys or wheel reports. A sideways swipe goes to the session on that
side ([Sessions and tabs](#sessions-and-tabs)). A tap brings up the keyboard;
the end of a swipe does not.

To copy text, touch and hold a word until it is selected. Keep the finger
down and move it to select more, or lift it and drag the handle at either end.
**Copy** in the menu puts the text on the clipboard and ends the selection;
**Select All** takes the whole scrollback. Scrolling keeps the selection, so
a selection can be longer than the screen: scroll, then drag the handle on. A
tap ends the selection. Copying works in full-screen programs too, on what
the screen shows.

### The key bar

On an iPhone, a row of keys sits above the on-screen keyboard. From left to
right:

| Key | Effect |
|---|---|
| ⎋ | Escape. |
| ⇥ | Tab. |
| ⌃ | Control, applied to the next key. Hold it while typing to apply it to several keys. |
| Arrow pad | Swipe in a direction to send arrow keys, with a light tap for each one; holding the swipe repeats after half a second, each repeat with its tap. A swipe stays on its axis: one that goes up or down sends no Left or Right, however far it drifts, until the finger comes back to the middle or lifts. |
| Your keys | A strip of keys that scrolls sideways. |
| Paste | Pastes the clipboard. |
| Settings | Opens Settings. |
| Hide keyboard | iPhone only. Dragging down from the terminal onto the keyboard also hides it, with the key bar, as in Messages. |

The strip of your own keys starts with the **Agents** preset: compose ✎,
sessions ⧉, Shift-Tab ⇤, ⌥ (Alt, used like ⌃), Shift-Return ⇧↵, ^C, the
characters `~ | / \ ` and `-`, and Home, End, Page Up, and Page Down. Two other
presets exist: **Shell** (^C ^D ^Z ^R ^A ^E and shell punctuation) and
**Editors** (control keys used by nano and Emacs-style editors).

To change the keys, touch and hold the strip for about a second, or open
Settings > Terminal > Key Bar. In the editor:

- **Add Key** asks for a label (up to 8 characters) and what the key sends;
- Edit reorders and deletes keys;
- a preset replaces the whole strip after asking.

What a key can send:

| Form | Example | Sends |
|---|---|---|
| A key name, with modifiers | `ctrl+c`, `shift+tab`, `alt+left`, `f5`, `pgup` | That key. Names: `up`, `down`, `left`, `right`, `home`, `end`, `pgup`, `pgdn`, `insert`, `delete`, `tab`, `enter`, `esc`, `backspace`, `f1` to `f12`. |
| `text:` | `text:ls -la\n` | The text, with `\e`, `\n`, `\r`, `\t`, `\xHH`, and `\uHHHH` escapes, up to 256 bytes. |
| `modifier:` | `modifier:alt` | A sticky Control or Alt key. |
| An action | `paste`, `compose`, `sessions`, `find`, `prompt-prev`, `prompt-next` | Pastes, opens the compose box, lists the sessions, opens the find bar, or moves to the previous or next shell prompt. |

The bar holds at most 48 keys. The layout is stored as JSON, which Linux
programs can read and write as `/proc/ish/defaults/key_bar`; the app checks
the layout when loading it.

### A hardware keyboard

With a hardware keyboard, programs receive Control and Alt combinations,
function keys, and modified arrow keys. Shortcuts handled by Termios:

| Shortcut | Effect |
|---|---|
| ⌘T, ⌘W | New session, close session. |
| ⌘⇧T | New session in the current session's directory. |
| ⌘1 to ⌘9 | Go to that session. |
| ⌘⇧] and ⌘⇧[ | Next and previous session. |
| ⌘F, ⌘G, ⌘⇧G | Find, next match, previous match. |
| ⌘K | Clear the scrollback. |
| ⌘E | Open or close the compose box. |
| ⌘+, ⌘-, ⌘0 | Larger, smaller, and the font size from Settings. |
| ⌘↑, ⌘↓, ⌘⇧C | Previous prompt, next prompt, copy the last command's output (needs shell integration, below). |
| ⌘, | Settings. |
| ⌘N, ⌘⇧W | New window and close window, where the device supports several windows. |

Settings > External Keyboard has **Option → Meta** (Option sends Escape and
the key, as many terminal programs expect), **Backtick → Escape**, **Send
ctrl-space to terminal**, and **Hide with external keyboard** for the key bar.
To use Caps Lock as Control, set it in the iOS Settings app under General >
Keyboard > Hardware Keyboard > Modifier Keys.

### The compose box

The compose box is a text field above the keyboard for writing a longer
command or message with the normal iOS keyboard, including autocorrection
and dictation. Open it with the ✎ key or ⌘E. Return starts a new line;
**Send** (or ⌘Return) sends the whole text at once, as one paste, then
presses Enter unless the return-symbol button is switched off. Esc or the
close button closes the box. The clock button (Recent Prompts) lists the last
30 texts sent. The compose box needs iOS 15.

### Sessions and tabs

Each session is a separate shell. Start one with ⌘T, the **+** in the tab
strip, or the sessions key ⧉; touch and hold **+**, or press ⌘⇧T, for **New
Session Here**, which starts in the directory the current shell last
reported. The tab strip appears once there are two sessions. Tap a tab to
switch to it, and touch and hold a tab to rename or close it. A sideways
swipe on the terminal goes to the next or previous session; swiping left past
the last session starts a new one. The ⧉ key opens a list of all sessions
with the last line of each and its state, such as "waiting at the prompt",
"running a command", or "output 2 min ago"; swipe a row to close or rename
that session. A bell badge marks a session that rang the bell or posted
a notification while it was not on screen. A window holds up to nine
sessions.

Closing a session stops the programs running in it, after asking. When the
shell in a session exits, the session closes. A session's title is the one
its program sets, or `Shell N`.

With **Restore Screens** on (Settings > Terminal, off by default), Termios
saves what each session shows, with up to 2,000 lines of scrollback, when it
leaves the screen and every 30 seconds. If iOS ends the app, the next launch
shows the saved screens with a line such as "Previous session ended: iOS
closed the app in the background to free memory", and starts new shells
below them. The programs that were running are not restored. With the
setting off, the first launch after the app was closed shows a hint with a
**Settings** button.

**Wrap at Words** (Settings > Terminal, on by default) moves a word that
does not fit at the end of a row to the next row in the output of commands.
Editors, pagers, the line being typed, and other text a program places itself
wrap where the row ends. Copying gives the original lines.

### Search

⌘F, or **Find** in the menu that appears after selecting text, opens a find
bar at the top of the terminal. It searches the scrollback as you type and
shows "n of m". **Aa** makes the search case-sensitive. The arrows, Return,
⌘G, and ⌘⇧G move between matches; Esc closes the bar. Regular expressions are
not supported.

### Copy and paste

Touch and hold to start a selection and drag to extend it; a tap clears it.
The menu offers **Copy**, **Select All**, and **Find**, and **Open Link** on a
link. When the shell marks its prompts and command output with the OSC 133
sequences, the menu also offers **Copy Last Output**,
**Previous Prompt**, and **Next Prompt**.

Paste with the Paste key, a `paste` key in the key bar, or ⌘V. Programs that
ask for bracketed paste receive the text marked as a paste. When the program
has not asked for that, pasting text with line breaks or control characters
first asks **Paste N Lines?**, with **Paste**, **Paste as One Line**, and
**Cancel**, because each line break would act as Enter. **Confirm Multi-line
Paste** in Settings > Terminal turns the question off. A long paste is fed in
gradually; Ctrl-C stops the rest.

Programs can also use the clipboard: see
[The clipboard](files.md#the-clipboard). A program writing the OSC 52
sequence can always set the clipboard; reading the clipboard that way needs
**Programs Can Read Clipboard** in Settings > Terminal, which is off.

### Links

Web addresses and OSC 8 hyperlinks in the output are recognised. Tapping a
link shows its full address and asks before opening it; touching and holding
it offers **Open Link** in the menu. While a program uses the mouse, a tap
goes to the program instead. Only `http` and `https` links open, in the
browser.

### Font size and appearance

Pinch to change the font size of a window (6 to 36 points) for the current
launch; ⌘0 returns to the size set in Settings > Appearance. The Appearance
screen also sets the theme, font, accent, colour scheme (light, dark, or the
system's), cursor style and blinking, and whether the status bar is hidden.
Themes can be imported. The preview at the top shows the 16 colours, a
selection, and the cursor.

The default theme, **Termios**, is a pair: **Termios Dark** (`#ebeef0` on
`#12141a`) and **Termios Light** (`#12141a` on `#f0f0ec`). The pair follows the
system appearance unless the colour scheme is set to Light or Dark; picking
Termios Dark or Termios Light keeps one. Two classic looks sit beside it:
**phosphor-green** (`#3dff7a` on `#060d05`) and **phosphor-amber** (`#ffb000`
on `#110a02`), after the monochrome terminals of old. Their 16 colours stay
in the phosphor's hue family but differ in lightness and tint, so red and
green, blue and cyan, and the other pairs programs use stay distinguishable,
and each colour meets the same contrast minimums as Termios Dark. The other
built-in themes (xterm, tango, dracula, and the rest) keep their names.

An install that never picked a theme moves from xterm, the earlier default,
to Termios; an install that picked another theme keeps that theme. Earlier
versions recorded xterm even when it was not picked, so someone who did pick
xterm picks it again once.

The 16 colours are built from the brand hues: verdigris as green, sodium as
yellow, cyanotype as blue, and plum as magenta, with an iron-oxide red and a
teal cyan. Where a hue is too faint on a background, that slot holds a
lighter (dark theme) or darker (light theme) version of it. Contrast against
the background (WCAG 2), checked by `tests/terminal/colors_test.c`, which
prints this table:

| Slot | Termios Dark | Contrast | Termios Light | Contrast |
|---|---|---|---|---|
| 0 black | `#12141a` | 1.00 | `#12141a` | 16.11 |
| 1 red | `#cc6352` | 4.80 | `#a8402f` | 5.34 |
| 2 green | `#3e8f7f` | 4.77 | `#255d52` | 6.64 |
| 3 yellow | `#b8860b` | 5.66 | `#85610a` | 4.95 |
| 4 blue | `#5a86bd` | 4.89 | `#36598a` | 6.22 |
| 5 magenta | `#ab7099` | 4.83 | `#8f5480` | 4.90 |
| 6 cyan | `#4fa6c0` | 6.62 | `#2c748e` | 4.60 |
| 7 white | `#b3b9bf` | 9.30 | `#7d838b` | 3.35 |
| 8 bright black | `#6c747e` | 3.89 | `#5b6169` | 5.47 |
| 9 bright red | `#e8907f` | 7.65 | `#c4543f` | 3.92 |
| 10 bright green | `#5cbfa9` | 8.31 | `#357d6f` | 4.26 |
| 11 bright yellow | `#e2b44a` | 9.52 | `#a47708` | 3.52 |
| 12 bright blue | `#86abdb` | 7.77 | `#4a78b0` | 3.99 |
| 13 bright magenta | `#cc98bf` | 7.72 | `#a0608f` | 4.03 |
| 14 bright cyan | `#85cde0` | 10.35 | `#3b91b0` | 3.13 |
| 15 bright white | `#ebeef0` | 15.80 | `#ebeef0` | 1.02 |

On Termios Dark, the test requires at least 4.5:1 for every colour except
black (the background ink) and bright black (3:1). Termios Light needs at
least 4.5:1 for black and the six normal hues, and 3:1 for white, bright
black, and the bright hues; bright white there is the paper's own ink. The
test also simulates protanopia, deuteranopia, and tritanopia (three kinds of
colour blindness) and requires green and cyan, blue and magenta, red and
green, red and yellow, and blue and cyan to stay apart.

**Accent.** Settings > Appearance > Accent picks one of five: **Monochrome**
(the default: the foreground ink, no hue), **Verdigris** `#3e8f7f`,
**Sodium** `#b8860b`, **Cyanotype** `#4a78b0`, and **Plum** `#a0608f`. The
accent colours:

- the cursor: a block of the accent with the character under it in the
  background colour (a theme that gives a cursor colour other than its
  foreground keeps its own);
- the selection: a translucent fill of the accent (25% for Monochrome, 35%
  for a hue) with text in its own colour;
- buttons and checkmarks in Settings;
- Control and Option on the key bar while they are latched (filled with the
  accent, labelled in the ink that reads on it);
- the fill of the active session tab.

Programs' colours stay the theme's: the accent never changes the 16 colours
or colours a program sets. Links keep their text colour; the terminal marks
them only while a pointer hovers over them.

When an accent has less than 3:1 contrast against a background, a darker
version is used on light backgrounds and a lighter one on dark backgrounds,
and the foreground ink if that version also falls short. On the default
backgrounds only Sodium on Termios Light needs a different version: it
becomes `#a47708` (3.52:1). Every accent keeps the default foreground at least
4.5:1 against its selection fill.

Linux programs read the theme and accent from `/proc/ish/defaults/theme` and
`/proc/ish/defaults/accent` (JSON strings, for example `"monochrome"`), and
`color_scheme` gives 0 for the system's, 1 for light, and 2 for dark. A program
may write `accent` with one of the five names and `theme` with the name of an
installed theme; any other value fails with `EIO` and leaves the setting as
it was:

```sh
cat /proc/ish/defaults/accent
printf '"verdigris"' > /proc/ish/defaults/accent
```

### Notifications from programs

A program that writes the OSC 9 or OSC 777 notification sequence, as some
build tools and agent programs do, shows a notification when its session is
not on screen. These notifications appear only if notifications were already
allowed, for example by running `termios notify` once. A program can also
show progress with OSC 9;4, which draws a thin bar on its tab. With **Notify
on Bell** on (Settings > Terminal, off by default), a session that is not on
screen and rings the bell posts a notification, at most one every 30 seconds.
With **Haptic on Bell** on (also off by default), a bell in the session on screen
plays a light haptic tap instead of staying silent, at most two a second.

## Settings

The Settings button on the key bar, or ⌘, opens Settings:

| Item | Contents |
|---|---|
| Appearance | Theme, font, size, accent, colour scheme, cursor, status bar. |
| External Keyboard | Option and backtick mapping, Control-Space, hiding the key bar. |
| Terminal | Key Bar, Full Screen, Keep Programs Running (on by default, see [Keeping work alive](background.md)), Restore Screens, Confirm Multi-line Paste, Programs Can Read Clipboard, Wrap at Words, WebGL Renderer, Inline Images (sixel and iTerm2 images), Notify on Bell, Haptic on Bell; in the widget build also Show Session Text in Widgets and Live Activity for Kept Sessions (both off by default, see [Widgets](../WIDGETS.md)). |
| Keep Screen Turned On | Stops the screen dimming while Termios is in front. |
| Filesystems | The Linux systems installed in the app: import, export, rename, choose which one starts, and whether they go into device backups (off by default). |
| Mounts | Folders from the Files app; see [Files in and out](files.md). |
| Permissions | What Linux programs may do, safe mode, and the developer mode switches; see [Permissions and safe mode](permissions.md). |
| Reset Rootfs | Replaces the Linux system with a fresh copy, after asking; everything in it is lost. |
| Send Feedback | Opens the issue tracker. Below it, after the app ended on an error in its own code, a **Last Fault** row with the time and one line, to copy into a report ([troubleshooting](troubleshooting.md#the-app)). |

At the bottom, under the version, a sideloaded build shows when its signing
expires: the date its provisioning profile (the signing file inside the app)
ends, seven days after signing with a free Apple ID. After that date iOS no
longer opens the app until it is signed again. Builds without a profile, such
as simulator builds, show no date. When notifications are allowed, Termios
posts one notification two days before the date; it never asks for the
permission just for this notification.
`termios doctor` prints the same date as `signature.profile-expiry`, and
`termios facts` as `profile_expires`.

### Full screen

**Full Screen** (Settings > Terminal, off by default) hides the key bar and
the status bar, so that the terminal fills the screen; programs see the
larger terminal size. With full screen on, the Settings button on the key bar
is hidden too, and on an iPhone the keyboard hides only by dragging down from
the terminal onto it. Three ways turn full screen off, none of which needs a
hardware keyboard:

- a two-finger double tap on the terminal, which also turns it on (with
  VoiceOver on, the same gesture, the Magic Tap, only turns it off);
- the **Full Screen** switch for Termios in the iOS Settings app, read
  again each time Termios comes to the front;
- Settings > Terminal > Full Screen, reached with ⌘, on a hardware keyboard.

A start in full screen shows the way out for a moment.

Holding the Settings button for five seconds adds an advanced section:
**Launch cmd** (default `/bin/login -f root`), **Boot cmd** (default
`/sbin/init`), **Export container**, and **Reset ios mounts**. On a system set
up with a user, sessions run `/usr/local/libexec/termios/login-as USER` while
Launch cmd is left at the default. A changed launch command is used as it is,
and the setup screen is not shown while it is changed. Each command, with its
arguments, must fit in 4096 bytes; a longer one is never run shortened:
Termios shows "could not start session" (launch command) or "could not
boot" (boot command) with a note to shorten it.

A wrong launch or boot command can stop the terminal from starting. To undo
such a change, turn on **Recovery Mode**, one of the two switches for Termios
in the iOS Settings app: with it on, Termios opens straight into its Settings
without starting Linux. The other switch, **Full Screen**, is the same setting
as in Settings > Terminal (see [Full screen](#full-screen)).
