# Guest commands

Termios provides commands that let programs in the Linux guest (the Linux
system inside the app) reach iOS services. They are subcommands of one
command, `termios`:

```sh
termios help                  # list the subcommands
termios version               # print the Termios version and build
termios info | jq .battery_level
termios open https://example.com
termios notify -t build "finished"
termios web open --headless http://127.0.0.1:8000/ && termios web text h1
termios SUBCOMMAND -h         # options of a subcommand
```

Any other subcommand runs, git-style, the guest program `termios-NAME` found
on `PATH`. `termios setup`, `termios remote`, `termios mcp`, `termios jit`,
`termios bus`, `termios ssh-agent`, `termios sshd`, `termios session`,
`termios keep`, `termios busy`, `termios wake-lock`, and
`termios wake-unlock` are such programs, and `termios help` lists the ones
installed. The program runs as an ordinary guest process with the arguments
and exit status unchanged; it gains nothing from being started through
`termios`. A name containing `/` or starting with `-` exits 2, and so does an
unknown subcommand, with a message on stderr.

The hyphenated names (`termios-notify`, `termios-setup`, and so on) still work
for existing scripts, with the same options and exit statuses, and `xdg-open`
reaches `termios open`. A command given more than 1,024 arguments exits 2. No
package in the Alpine repositories installs an executable named `termios`; the
name otherwise belongs to the C header `<termios.h>` and its manual page,
termios(3), which `man termios` still shows.

The commands are registered at startup as in-process
[native offload](NATIVE_OFFLOAD.md) handlers (app code that runs in place of a
guest program) in the `iSH-ARM64` reference apps. For each command the app
creates a placeholder file in `/usr/local/bin` when no file exists there, so
the shell finds the command through `PATH`. An existing file is never changed,
with one exception: `/usr/local/bin/termios` itself is a small guest script
that lists the subcommands, starts the self-test, and runs the `termios-NAME`
programs, and the app keeps it up to date as long as it carries the
`Termios-managed` marker.

Only running exactly `/usr/local/bin/NAME` reaches the app's command, so a
program of the same name elsewhere in the guest is unaffected, and
`NO_OFFLOAD=1` in the environment turns the commands off. The placeholder
only runs if the app could not handle the command, and then exits with status
127. Output is passed to the guest byte for byte.

The commands run on the calling guest task. They receive their arguments
exactly as typed: text that begins with `/` stays text, and a file name is a
guest path, absolute or relative to the current directory. Ctrl-C, `SIGTERM`,
`SIGHUP`, `SIGQUIT`, and `SIGKILL` cancel a waiting command within about 0.1
seconds: the command closes any sheet or alert it showed and exits with 128
plus the signal number. A text or barcode recognition request and a file being
copied finish their current step first.

Commands that take file names read and write those files only through the guest
filesystem, including folders mounted from the Files app. Symbolic links and
ownership therefore behave as they do for Linux programs, error messages name
the guest path, and a file a command creates, such as the `termios preview -s`
snapshot, is visible to the guest at once in any directory.

Every command prints its usage on stdout and exits 0 when given `-h`. Commands
that report data print one JSON object on stdout. Exit statuses shared by the
commands:

| Status | Meaning |
|---|---|
| 0 | Success. |
| 1 | The user cancelled or declined, or the system refused the request. |
| 2 | Usage error or invalid argument. |
| 3 | The command needs Termios in the foreground and it is not. |
| 4 | Timed out. |
| 5 | Denied by the permission policy ([GUEST_POLICY.md](GUEST_POLICY.md)); retrying does not help. |
| 6 | Another command is showing a sheet or alert, or a permission prompt is open. |
| 7 | A rate or prompt limit; stderr names the wait (`try again in N s`). |

Commands that show a sheet or alert do so one at a time; a second one exits 6
at once. If Termios is briefly inactive, for example under a system permission
prompt or Control Center, or another sheet is still animating away, a command
waits up to three seconds before giving up with status 3. Sheets and alerts
have a default limit of 600 seconds, changed with `-T SECONDS`; when that time
passes, the command closes its sheet and exits 4. Options may come before or
after the other arguments, and `--` ends the options.

Scripts written for Termux can use the same features through `termux-*`
commands; see [TERMUX_COMPAT.md](TERMUX_COMPAT.md).

The subcommands are described on one page per area:

| Page | Subcommands |
|---|---|
| [Links, sharing and other apps](guest-commands/links.md) | `open`, `xdg-open`, `sms`, `share`, `open-in`, `shortcut`, `install-ipa` |
| [Notifications, keep-alive and downloads](guest-commands/notifications.md) | `notify`, `keepalive`, `download` |
| [Dialogs, speech and haptics](guest-commands/dialogs.md) | `dialog`, `say`, `toast`, `haptic` |
| [Web preview, diff view, web driver and file server](guest-commands/web.md) | `preview`, `diff`, `web`, `serve` |
| [Photos, camera, contacts, scanning and audio](guest-commands/media.md) | `pick`, `convert-image`, `camera`, `contacts`, `scan`, `ocr`, `barcode`, `media`, `midi`, `record`, `listen`, `voices` |
| [Device information, controls and secrets](guest-commands/device.md) | `info`, `torch`, `brightness`, `audio`, `sensor`, `network`, `location`, `ble`, `auth`, `secret`, `facts`, `selftest` (also `doctor`; the report format is in [SELFTEST.md](SELFTEST.md)) |
| [Clipboard](#clipboard) | `clipboard` |
| [Files](FILES.md) | `files`, `mounts`, `export`, `quicklook` |
| [SSH key agent](HOST_BUS.md#ssh-key-agent) | `ssh-key` |
| [JIT lane](JIT_LANE.md#termios-jit-exec) | `jit-exec` |
| [Log in from another computer](INBOUND_ACCESS.md) | `sshd`, `session` |
| [Kept programs](KEEP.md) | `keep`, `keep send`, `keep screen` |
| [Sessions dashboard](SESSIONS.md#termios-sessions) | `sessions` |
| [Developer mode](DEVELOPER_MODE.md) | `dev` |

The sections below link each subcommand to its page.

## termios info

Print device and app facts as JSON. See [the termios info section](guest-commands/device.md#termios-info).

## termios open, xdg-open

Open a URL in the browser, or, with -a, in another app (`xdg-open` is the same command). See [the termios open section](guest-commands/links.md#termios-open-xdg-open).

## termios notify

Post a notification or ask a question answered from the lock screen. See [the termios notify section](guest-commands/notifications.md#termios-notify).

## termios keepalive

Keep Termios running in the background, hold it while busy jobs run, and report suspensions. See [the termios keepalive section](guest-commands/notifications.md#termios-keepalive).

## termios share

Share files or stdin with the share sheet. See [the termios share section](guest-commands/links.md#termios-share).

## termios open-in

Offer a file to another app. See [the termios open-in section](guest-commands/links.md#termios-open-in).

## termios sms

Open a text message, filled in, for the user to send. See [the termios sms section](guest-commands/links.md#termios-sms).

## termios dialog

Ask with an alert (confirm|input|choose) or a sheet (checkbox|date|time|counter). See [the termios dialog section](guest-commands/dialogs.md#termios-dialog).

## termios say

Speak text. See [the termios say section](guest-commands/dialogs.md#termios-say).

## termios toast

Show a short message in a banner inside Termios, only while it is in front. See [the termios toast section](guest-commands/dialogs.md#termios-toast).

## termios haptic

Play a haptic pattern. See [the termios haptic section](guest-commands/dialogs.md#termios-haptic).

## termios shortcut

Run a Shortcut and print its result. See [the termios shortcut section](guest-commands/links.md#termios-shortcut).

## termios preview

Show a web page, with snapshot, script, and console capture. See [the termios preview section](guest-commands/web.md#termios-preview).

## termios diff

Show git diff, or a diff on stdin, in a view made for the phone. See [the termios diff section](guest-commands/web.md#termios-diff).

## termios web

Drive a web page for testing: open, click, type, wait, query, snapshot. See [the termios web section](guest-commands/web.md#termios-web).

## termios pick

Copy photos or videos the user picks into a directory, optionally as JPEG or PNG, scaled down, or without their location. See [the termios pick section](guest-commands/media.md#termios-pick).

## termios convert-image

Convert an image file to JPEG or PNG, scale it down, or remove its location. See [the termios convert-image section](guest-commands/media.md#termios-convert-image).

## termios camera

Take a photo; -c also reads barcodes and QR codes. See [the termios camera section](guest-commands/media.md#termios-camera).

## termios contacts

Print the contacts the user picks. See [the termios contacts section](guest-commands/media.md#termios-contacts).

## termios scan

Scan a document with the camera into a PDF. See [the termios scan section](guest-commands/media.md#termios-scan).

## termios ocr, termios barcode

`ocr`: recognise text in an image file, on the device; `barcode`: read barcodes and QR codes in an image file. See [the termios ocr section](guest-commands/media.md#termios-ocr-termios-barcode).

## termios record, termios listen, termios voices

`record`: record from the microphone to a file; `listen`: transcribe speech from the microphone or an audio file; `voices`: list the speech voices. See [the termios record section](guest-commands/media.md#termios-record-termios-listen-termios-voices).

## termios media

Play an audio file from the guest: `play`, `pause`, `resume`, `stop`, `info`. See [the termios media section](guest-commands/media.md#termios-media).

## termios midi

List MIDI instruments, watch incoming messages, and send notes or raw bytes. See [the termios midi section](guest-commands/media.md#termios-midi).

## termios dev

Developer mode: list, compare, restore, and export edited copies of the app's guest files, and load the terminal page from the guest. Off unless turned on in Settings. See [Developer mode](DEVELOPER_MODE.md).

## termios sessions

List the terminal sessions, kept programs, queued and running jobs, and busy work, as a table or as JSON (`--json`). Read-only and always allowed. See [Sessions dashboard](SESSIONS.md#termios-sessions).

## termios torch, termios brightness, termios audio

`torch`: switch the torch on or off; `brightness`: print or set the screen brightness; `audio`: print the output volume and audio route. See [the termios torch section](guest-commands/device.md#termios-torch-termios-brightness-termios-audio).

## termios sensor, termios network

`sensor`: print a motion, attitude, pressure, proximity, and step reading; `network`: print network interfaces and the current path. See [the termios sensor section](guest-commands/device.md#termios-sensor-termios-network).

## termios location

Print the device position with its accuracy, altitude, speed, course, and time. See [the termios location section](guest-commands/device.md#termios-location).

## termios ble

Find nearby Bluetooth LE devices, list a device's services, read, write, and follow its characteristics, and exchange bytes with a serial-style device. Off unless turned on in Settings. See [the termios ble section](guest-commands/device.md#termios-ble).

## termios auth

Ask the device owner to authenticate. See [the termios auth section](guest-commands/device.md#termios-auth).

## termios secret

Store and read secrets in the Keychain. See [the termios secret section](guest-commands/device.md#termios-secret).

## termios download

Download a URL in the background, even while Termios is suspended. See [the termios download section](guest-commands/notifications.md#termios-download).

## termios install-ipa

Hand an app package to an installer app. See [the termios install-ipa section](guest-commands/links.md#termios-install-ipa).

## termios serve

Serve a guest directory over HTTP on 127.0.0.1. See [the termios serve section](guest-commands/web.md#termios-serve).

## termios facts, termios selftest

`facts`: print the app's signature, entitlements, memory, and permission states; `selftest`: check what works on this device and write a report. See [the termios facts section](guest-commands/device.md#termios-facts-termios-selftest).

## termios files, termios mounts, termios export, termios quicklook

`termios files`, `termios mounts`, `termios export`, and `termios quicklook` move
files between the Files app and the guest; see [Files](FILES.md).

## termios ssh-key

Create, list, or delete SSH keys kept in the Secure Enclave, for `termios ssh-agent`. See [SSH key agent](HOST_BUS.md#ssh-key-agent).

## termios keep

Keep a long-lived terminal program running between visits and start it
again where it left off; `--detached` starts it without attaching. See
[Kept programs](KEEP.md).

## termios keep send

Type a line into a running kept program, then press Enter. See [Sending a
line to a kept program](KEEP.md#sending-a-line-to-a-kept-program).

## termios keep screen

Print the text a running kept program shows. See [Reading what a kept
program shows](KEEP.md#reading-what-a-kept-program-shows).

## termios jit-exec

Run a JIT lane job file for `termios jit` in a hidden web view. See [JIT lane](JIT_LANE.md#termios-jit-exec).

## Clipboard

The terminal exposes the iOS clipboard as the device `/dev/clipboard`, and
`termios clipboard` does the same as a command:

```sh
echo hello > /dev/clipboard   # copy
cat /dev/clipboard            # paste

termios clipboard set [-t TYPE] [--] [TEXT... | FILE]
termios clipboard get [-t TYPE] [-o FILE]
termios clipboard types
```

`set` replaces the clipboard with the words of `TEXT` joined by spaces, or,
without `TEXT`, with stdin exactly as read (a trailing newline included). The
text must be UTF-8 and at most 8 MiB, the device's limit. `get` prints the
text on the clipboard exactly, with no newline added, and nothing when the
clipboard holds no text; when stdout is a terminal, control characters other
than newline and tab are removed. iOS may ask whether Termios may paste text that
another app copied. `-o FILE` writes the clipboard to a guest file instead of
stdout.

`TYPE` is `text` (the default; `text/plain`, `text/plain;charset=utf-8`,
`UTF8_STRING`, and `STRING` mean the same) or `image/png` (also `image`).

`get -t image/png` writes the clipboard's image as an upright PNG of at most
4096 pixels on its longer edge and 64 MiB, without its metadata. It refuses
to write to a terminal (status 2) and exits 1 when the clipboard holds no
image, or one that is not opened (see below).

`set -t image/png FILE` (any `image/` type is accepted) copies the image in
`FILE`, or stdin, of at most 32 MiB. The bytes never reach the clipboard as
they are, since other apps, and other devices through Universal Clipboard,
decode what is pasted. Instead, the image is written again, upright and
without metadata, as JPEG for a JPEG or HEIC image and as PNG for the rest.

Both directions decode inside the app under the rules of
`termios convert-image` (JPEG, PNG, HEIC/HEIF, GIF, and WebP only, at most 64
megapixels, one job at a time with a short line; status 6 when the line is
full).

`types` prints what the clipboard holds, one MIME type per line:
`text/plain;charset=utf-8` and `text/plain` for text, `image/png` for an
image, nothing when the clipboard is empty. It does not make iOS show its
paste prompt. Like `get`, `types` asks for `clipboard.read`, since it tells a
program what was copied.

### Clipboard commands of other systems

Programs written for Linux or macOS often call `xclip`, `xsel`, `wl-copy`,
`wl-paste`, `pbcopy`, or `pbpaste`, and Termux scripts call
`termux-clipboard-get` and `termux-clipboard-set`. Termios installs launchers
of these names in `/usr/local/bin` that translate the calls to
`termios clipboard` (the script is `/usr/local/share/termios/clipboard.sh`).
A real `xclip` or `wl-clipboard` from `apk` is not shadowed: no launcher is
created where a program of that name is installed in `/usr/bin` or `/bin`, and
a launcher made earlier runs such a program instead of itself when that
program can work (see the end of this section).

The image calls follow the tools' manual pages,
[xclip(1)](https://github.com/astrand/xclip/blob/master/xclip.1) and
[wl-clipboard(1)](https://github.com/bugaevc/wl-clipboard/blob/master/data/wl-clipboard.1),
and their sources for the exit statuses:

| Call | Result |
|---|---|
| `wl-paste --list-types`, `wl-paste -l` | The types from `termios clipboard types`; status 1 ("Nothing is copied") when empty. |
| `wl-paste --type image/png`, `-t image` | The image as PNG, with no newline added; status 1 when there is no image. |
| `wl-paste` with no type | The text with a newline added (`-n`: none), or the image when there is no text. |
| `wl-copy --type image/png < FILE`, or `wl-copy < FILE` for a file that starts like an image | Copies the image. |
| `xclip -selection clipboard -t TARGETS -o` | `TARGETS`, then `UTF8_STRING`, `STRING`, `text/plain;charset=utf-8`, and `text/plain` for text and `image/png` for an image; status 1 when empty. |
| `xclip -selection clipboard -t image/png -o` | The image as PNG; status 1 ("target image/png not available") when there is none. |
| `xclip -selection clipboard -t image/png -i FILE` | Copies the image in `FILE` (or stdin). |
| `xclip -o`, `xclip -i`, `xsel`, `wl-copy TEXT`, `pbcopy`, `pbpaste`, and the rest | Text. |

Any other type is reported as not available, with status 1. Every failure,
a refusal by the permission policy included, is status 1, the only failure
status these tools have; the reason is on stderr. Text printed to a terminal
has its control characters removed, as `termios clipboard get` does; text
printed to a pipe or file is exact, as with the real tools. File names given
to `xclip` are read as they are, spaces and wildcard characters included.

A real `xclip` or `xsel` installed with `apk` runs instead of these only while
`DISPLAY` is set, and a real `wl-copy` or `wl-paste` only while
`WAYLAND_DISPLAY` is set: without a display server the real programs cannot
reach any clipboard.

| Status | Meaning |
|---|---|
| 0 | Done. |
| 1 | `get`: pasting was not allowed; with `-t image/png`, no image on the clipboard, or one that is not opened or is too large; `-o FILE` not written; `set -t image/png`: the image could not be written again. |
| 2 | Usage error or an unsupported type; `set`: stdin unreadable, not UTF-8, or more than 8 MiB, or not an image with `-t image/png`; `get -t image/png` with stdout a terminal. |
| 5 | Denied by the permission policy. |

The command form exists so that a refusal is reported as an exit status:
reading or writing the device can only fail with an I/O error. Text `set`
replaces an image on the clipboard, and `set -t image/png` replaces text.

## Location

Reading `/dev/location` prints the device position as `latitude,longitude`
lines. The first read asks for location permission. Reading the device also
needs `termios keepalive location-data on`, confirmed with a tap; this setting
is off at every launch.
[`termios location`](guest-commands/device.md#termios-location) prints the
position with its accuracy, altitude, speed, course, and time as JSON.
