# Phone features from the command line

Part of the [Termios manual](README.md). The `termios` command gives Linux
programs and scripts access to the phone. This chapter groups its subcommands
by task with one example each; [Guest commands](../GUEST_COMMANDS.md) and the
pages it links to are the full reference. The commands build and their
argument handling is tested in CI.

```sh
termios help                 # every subcommand with one line each
termios SUBCOMMAND -h        # the options of one subcommand
```

## Conventions

- Commands that report data print one JSON object. `apk add jq` installs a
  tool to read it, as in `termios info | jq .battery_level`.
- Commands that show something on screen (a sheet, an alert, a picker) need
  Termios in the foreground and show one thing at a time. They wait up to 600
  seconds for an answer; `-T SECONDS` changes that.
- Ctrl-C cancels a waiting command and closes what it showed.
- File names are guest paths, relative to the current directory.

| Exit status | Meaning |
|---|---|
| 0 | Done. |
| 1 | Cancelled or declined by the user, or refused by iOS. |
| 2 | Wrong usage, or a missing or unsuitable file. |
| 3 | Termios was not in the foreground. |
| 4 | Timed out. |
| 5 | Denied by the permission policy or by the person at the prompt (see [Permissions and safe mode](permissions.md)). |
| 6 | Another command is already showing a sheet or alert. |
| 7 | A rate limit; the message says how long to wait. |

A script can therefore tell "the user said no" (1) from "try again when
Termios is in front" (3) or "wait for the other sheet" (6).

## Telling and asking the person holding the phone

| Task | Example |
|---|---|
| A notification when something finishes | `make test; termios notify -t tests "exit status $?"` |
| A question answered from the lock screen | `termios notify --ask "Merge?" --option yes --option no --wait 600` |
| A yes or no question on screen | `termios dialog confirm "Delete build output?" && rm -rf build` |
| A line of text from the user | `name=$(termios dialog input -d main "Branch to deploy")` |
| One choice from a list | `termios dialog choose "Environment" staging production` |
| Several choices, one per line | `termios dialog checkbox "Run which checks?" lint unit e2e` |
| A date, a time, or a number | `termios dialog date -d 2027-01-15 "Start date"`, `termios dialog time "Alarm"`, `termios dialog counter -r 1,20 "Copies"` |
| Speak | `termios say -l en-GB "The build has finished"` |
| A vibration | `termios haptic success` |
| Confirm it is the owner | `termios auth "Deploy to production?" && ./deploy.sh` |

Dialogs are always titled "A Linux program asks", so they cannot pass for a
question from iOS or from Termios itself. `checkbox`, `date`, `time`, and
`counter` show a sheet that cannot be swiped away, whose OK button takes taps
only a moment after the sheet appears. Dates are printed as `YYYY-MM-DD`
in the Gregorian calendar and times as `HH:MM` on the 24-hour clock
([Dialogs](../guest-commands/dialogs.md)). Questions and notifications are
described in [Keeping work alive](background.md#notifications-and-questions).

## Opening links and handing work to other apps

| Task | Example |
|---|---|
| Open a web page in the browser | `termios open https://example.com/docs` |
| Open another app's link | `termios open -a "mailto:team@example.com"` |
| Share text or files through the share sheet | `git log -5 | termios share` |
| Give a file to one app | `termios open-in slides.pdf` |
| Run a Shortcut and read its result | `termios shortcut -i "milk" "Add to Shopping List"` |
| Install an app built in the guest | `termios install-ipa build/MyApp.ipa` |

`termios open` opens only `http` and `https` links unless `-a` is given, and
never opens links that run Shortcuts, install apps, change settings, or reach
Termios itself. `xdg-open` is the same command, so programs that open a
sign-in page in a browser work unchanged. `termios shortcut` switches to the
Shortcuts app and back; only text comes back.

The other way round, Shortcuts and automations run Linux commands with the
Run Command, Run Script File, and Open Terminal with Command actions that
Termios adds to the Shortcuts app, once "Allow Shortcuts to run commands" is
on in Settings > Permissions. A command run in the background is stopped
after at most 15 seconds. For longer work, the Queue Job action queues a job
for the guest's job daemon, `termios jobd`, which runs a template defined in
Linux once "Allow Shortcuts to queue jobs" is on
([Keeping work alive](background.md#scheduled-launches-and-shortcuts)).
[Shortcuts](../SHORTCUTS.md) has both directions and worked examples.

## Files

| Task | Example |
|---|---|
| Use the folder the Files app shows as On My iPhone > Termios | `cp report.pdf /mnt/Termios/` |
| Copy a file in from the Files app | `termios files --to ~/papers` |
| Mount a folder from the Files app | `termios files -d` |
| List or refresh mounts | `termios mounts refresh` |
| Save a copy to the Files app | `termios export dist.zip` |
| Preview a file | `termios quicklook chart.png` |
| Copy photos in | `termios pick -n 3 ~/photos` |
| Read and write the clipboard | `termios clipboard get > note.txt` |

See [Files in and out](files.md).

## Camera, scanning and reading images

| Task | Example |
|---|---|
| Take a photo | `termios camera shelf.jpg` |
| Read a QR code with the camera | `termios camera -c | jq -r '.codes[0].payload'` |
| Scan a paper document to PDF | `termios scan receipt.pdf` |
| Recognise text in an image | `termios ocr screenshot.png` |
| Pick a photo as a JPEG without its location | `termios pick --jpeg --max-edge 2048 --strip-location ~/shots` |
| Convert a HEIC already in Linux | `termios convert-image IMG_0001.HEIC IMG_0001.jpg` |
| Read codes in an image file | `termios barcode label.png` |
| Pick contacts | `termios contacts -m` |

Text recognition runs on the phone. `termios ocr` prints the text, one line
for each line in the image. `--json` adds each line's confidence and
position, `--lang en-US,de-DE` names the languages, `--fast` trades accuracy
for speed, and `-` reads the image from standard input, as in
`curl -s URL | termios ocr -`. The photo, contact, and document pickers run
outside Termios and hand over only what the user picks.

## Sound and speech

| Task | Example |
|---|---|
| Record from the microphone | `termios record -d 30 memo.m4a` |
| Transcribe speech | `termios listen -d 15 -l en-GB` |
| Transcribe a recording | `termios listen memo.m4a` |
| List voices for `say` | `termios voices -l en-GB` |
| Play an audio file | `termios media play song.mp3` |
| Pause, continue, or stop it | `termios media pause`, `resume`, `stop`; `termios media info` |

While the microphone is open, an alert titled "A Linux program is recording"
with a Stop button stays on screen. Speech recognition uses only the phone
unless `-n` allows Apple's servers for a language the phone cannot handle.

`termios media` (also `termux-media-player`) plays one file at a time, even
with the silent switch on. Playback pauses when Termios goes to the
background or a call comes in, and `termios media resume` continues it once
Termios is in front again. Playing a file never keeps Termios running in the
background by itself ([termios media](../guest-commands/media.md#termios-media)).

## MIDI instruments

| Task | Example |
|---|---|
| List connected instruments | `termios midi list` |
| Print what an instrument plays | `termios midi monitor` (Ctrl-C ends it) |
| Play a note | `termios midi send 0 --note 60 --velocity 80 --ms 250` |
| Send raw MIDI bytes | `termios midi send "Launchkey Mini" b0 07 64` |

`termios midi` reaches instruments connected over USB, and Bluetooth
instruments already connected in another app such as GarageBand. Each use
asks for the **MIDI instruments** permission, every time by default; with
nothing connected, `list` prints nothing and asks nothing. A monitor allowed only
for now ends with exit status 5 when that permission ends. Pairing Bluetooth
instruments, MIDI network sessions, and MIDI 2.0 are not provided
([termios midi](../guest-commands/media.md#termios-midi)).

## The device

| Task | Example |
|---|---|
| Battery, memory, disk, thermal state | `termios info` |
| App version | `termios version` |
| Signature, entitlements, and permission states | `termios facts` |
| Torch | `termios torch on` |
| Screen brightness | `termios brightness 0.3` |
| Volume and audio route | `termios audio` |
| Motion, heading, and pressure | `termios sensor -p` |
| Network interfaces and connection type | `termios network` |

`termios info` includes `features`, which lists the options each subcommand
supports in this build, so a script can check for one before using it.

## Secrets

```sh
printf '%s' "$TOKEN" | termios secret set github-token
termios secret get github-token
termios secret list
```

`termios secret` keeps small secrets in the iOS Keychain of this phone. Every
`get` asks for Face ID, Touch ID, or the passcode. The Keychain storage
protects against other apps, backups, and someone holding the unlocked phone.
It does not protect against a malicious Linux program, which can ask for the
secret and receive it if the owner approves without reading.

## Working with an agent program on the phone

Agent programs, such as a coding assistant that runs in the terminal, read
files, run commands, and ask questions while they work. These parts of
Termios make that comfortable on a phone:

- **Photos a program can read.** iPhone photos are usually HEIC, which many
  programs cannot open, and carry the place they were taken.
  `termios pick --jpeg --max-edge 2048 --strip-location DIR` hands over an
  upright JPEG of a sensible size without the location, and
  `termios convert-image` does the same for a file already in Linux. Photos
  and videos shared to Termios land in `~/Inbox` without their location
  where it can be removed without re-encoding; the import notice names any
  file the location could not be removed from. Shared photos arrive as JPEG when
  Settings > Shared Photos says so
  ([shared photos and videos](../guest-commands/media.md#shared-photos-and-videos)).
- **Pasting a screenshot.** Programs that paste an image by running
  `wl-paste --type image/png` or `xclip -selection clipboard -t image/png -o`
  get the image on the iOS clipboard as PNG, through `termios clipboard`
  ([clipboard commands](../GUEST_COMMANDS.md#clipboard-commands-of-other-systems)).
- **Reviewing a change.** `termios diff` shows `git diff` (any `git diff`
  arguments work) in a view made for a narrow screen: a file list, word
  highlights, unchanged lines folded until tapped, and side by side when the
  phone is turned sideways. `git diff | termios diff -` shows a diff from
  any source ([termios diff](../guest-commands/web.md#termios-diff)).
- **Questions that reach the lock screen.** A program waiting for an answer
  can ask with `termios notify --ask ... --wait SECONDS`, answered from a
  notification while the phone is in a pocket
  ([Notifications and questions](background.md#notifications-and-questions)).
- **Staying alive.** `termios busy run -- COMMAND` keeps Termios running
  while a long task works, with a notification at the end
  ([Busy jobs](background.md#busy-jobs)).
- **Coming back to it.** `termios keep agent --resume 'COMMAND --continue'
  -- COMMAND` keeps the agent program in a tmux session between visits and,
  after the app was stopped, starts it again in the same directory with its
  own option to continue ([Kept programs](background.md#kept-programs)).
- **What such programs expect.** `termios setup apply agent-cli` installs
  the GNU tools, `bash`, Git, ripgrep, tmux, and the other programs these
  tools call, and `termios setup doctor agent` checks the rest
  ([Getting started](getting-started.md#setting-up-for-development)).
- **Fast searches.** `rg` runs as a native program at the phone's own speed,
  and so do the searches agent programs make with it
  ([Self-test and troubleshooting](troubleshooting.md#native-programs)).

## Background work, web pages and the self-test

| Task | Example | Chapter |
|---|---|---|
| Keep running in the background | `termios keepalive on` | [Keeping work alive](background.md) |
| Keep a program running between visits | `termios keep agent -- my-agent` | [Keeping work alive](background.md#kept-programs) |
| Queue a job, or run one every hour | `termios job add -- make test` | [Keeping work alive](background.md#jobs-and-services) |
| Download while suspended | `termios download -o big.iso https://example.com/big.iso` | [Keeping work alive](background.md#downloads-that-continue-while-suspended) |
| Serve a directory | `termios serve ~/site` | [Web apps and iOS apps](web-and-apps.md) |
| Look at a page | `termios preview http://127.0.0.1:8000/` | [Web apps and iOS apps](web-and-apps.md) |
| Drive a page in a test | `termios web open --headless http://127.0.0.1:8000/` | [Web apps and iOS apps](web-and-apps.md) |
| Check what works on this phone | `termios selftest` | [Self-test and troubleshooting](troubleshooting.md) |

## From programs that speak MCP

`termios mcp` is a server for the Model Context Protocol (MCP), which agent
programs use to call outside tools. It offers many of these commands as tools
to MCP clients running in the guest. The server is not installed
by default; [its README](../../tools/termios-mcp/README.md) shows how to copy
it into the guest and register it.
