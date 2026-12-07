# Termux compatibility

Scripts and tools written for Termux on Android call `termux-*` commands from
the Termux:API package and `pkg` from Termux's tools. Termios installs
commands with the same names and command lines, so many of those scripts run
unchanged in the guest. Each one translates the Termux options and output
format to a [`termios` subcommand](GUEST_COMMANDS.md).

They are POSIX shell scripts: `/usr/local/share/termios/termux-compat.sh`
holds them all, and `/usr/local/bin/termux-NAME` (and `/usr/local/bin/pkg`)
are small launchers for it. Termios writes these files at every start while
they still carry their `Termios-managed` line; a file of the same name that
you wrote yourself is never replaced. `termux-clipboard-get` and
`termux-clipboard-set` come with the terminal's clipboard commands, so they
are not part of this set.

Options, defaults and output formats were checked against Termux's own
sources: the scripts of `termux/termux-api-package` at commit `24e3583`
(30 November 2026) and the Android side, `termux/termux-api`, at commit
`7f2b91e` (30 November 2026), for every command below that is marked works
or partial. The Termux wiki was not consulted separately; where it and the
sources disagree, the sources are what Termux does.

Rules the commands follow:

- Usage errors exit 1, as Termux's commands do. Otherwise exit statuses pass
  through from `termios`: 0 success, 1 cancelled or refused, 3 Termios not in
  the foreground, 4 timeout, 6 another sheet or alert in the way. A command
  that cannot work on iOS prints one line to stderr saying why and exits 1.
- JSON output uses Termux's field names. Where Termux leaves a field out when
  it has no value (`termux-battery-status`), so does Termios; elsewhere a
  value iOS cannot provide is `null`. Nothing is filled in with a made-up
  value.
- Options iOS has no equivalent for are accepted and ignored, with a note on
  stderr, so a script does not stop on them.

## Commands

| Command | Status | What differs |
|---|---|---|
| `termux-battery-status` | Partial | `percentage` and `status` (`CHARGING`, `FULL`, `DISCHARGING`, `UNKNOWN`) are given; `plugged` only as `UNPLUGGED`, since iOS does not say whether power comes from AC, USB or wireless. `health`, `present`, `technology`, `temperature`, `voltage`, `current`, `current_average` and `level` are left out, as Termux leaves out fields it has no value for. |
| `termux-brightness` | Partial | `0`–`255` sets the brightness (iOS applies it while Termios is in front). `auto` fails: automatic brightness is a Settings switch. |
| `termux-call-log` | Not possible | Apps cannot read the call history. |
| `termux-camera-info` | Partial | `termios camera --list`: id `0` for the back camera and `1` for the front one, with `facing`; Android's details (output sizes, focal lengths, capabilities) are not reported. `termios camera --list` itself lists every lens with its type. |
| `termux-camera-photo` | Partial | `termios camera`: the system camera view opens and the user takes the picture. `-c 1` opens the front camera and `-c 0` (the default) the back one; another id is ignored with a message. The file is JPEG under the given name, except PNG for a name ending in `.png`. |
| `termux-clipboard-get`, `-set` | Works | Installed with the terminal's clipboard commands. |
| `termux-contact-list` | Not possible | Apps cannot list all contacts here; `termios contacts` returns the ones the user picks. |
| `termux-dialog` | Partial | `confirm`, `text` (the default), `radio`, `sheet`, `spinner`, `checkbox` (choices from `-v a,b,c`), `counter` (`-r MIN,MAX,START`, default 0,100,50), `date` and `time` work, with Termux's result: `{"code": -1, "text": ...}` for OK, `index` for the single choices, `values` (each with `index` and `text`) and a `text` such as `"[a, c]"` for `checkbox`, `confirm` answering `"yes"` with code -1 or `"no"` with code -2, and code -2 with empty text on cancel. `date` gives the date in the form of Java's `Date.toString()` at midnight, or in the `-d` pattern (the `SimpleDateFormat` letters y, M, d, E, H, h, m, s, a, z and Z, and quoted text); `time` gives `HH:MM`. `speech` listens with `termios listen` (its "recording" alert, up to 10 seconds) and gives the transcript. `-l` lists the widgets as text, as Termux does. `-m`, `-n` and `-p` (multi-line, numeric, password input) are ignored. |
| `termux-download` | Partial | A background download with `termios download`, to `-p PATH` or else into `~/storage/downloads` when it exists, otherwise the current directory, named after the URL; `-t` and `-d` are ignored. Unlike Termux, the command waits for the download. |
| `termux-fingerprint` | Partial | `termios auth -b`: Face ID or Touch ID after Termios's own confirmation alert. Result `auth_result` is `AUTH_RESULT_SUCCESS`, `AUTH_RESULT_FAILURE` or `AUTH_RESULT_UNKNOWN`, with `errors`; `failed_attempts` is `null` (iOS does not report it). |
| `termux-infrared-*`, `termux-nfc`, `termux-usb` | Not possible | No API for this hardware. |
| `termux-job-scheduler` | Partial | Jobs for [`termios jobd`](JOB_SPOOL.md), named `termux-job-ID`: with `--period-ms` a schedule (`termios job schedule add --every`, at least every 60 seconds; Android allows 15 minutes), without it a job queued at once. `--pending`, `--cancel` and `--cancel-all` list and remove them. Jobs run only while Termios runs and `termios jobd` is started (`termios service enable jobd`), and need `apk add python3`; the conditions (`--network`, `--charging` and the like) are ignored with a note, and a schedule always persists. |
| `termux-keystore` | Not provided | Termux's keystore creates and uses asymmetric keys (sign, verify) inside Android's keystore. `termios secret` stores secret values instead, a different thing; mapping one onto the other would mislead. |
| `termux-location` | Works | `termios location`: `latitude`, `longitude`, `altitude`, `accuracy`, `vertical_accuracy`, `bearing` (the course), `speed` and `elapsedMs` (the age of the position) come from iOS, each `null` where iOS has no value; `provider` is always `null`, since iOS does not say which source gave a position. `-r once`, `last` and `updates` work as in Termux, except that `last` takes a known position only up to 5 minutes old and otherwise waits for a new one; `-p` is ignored. Needs the `location` permission, off by default. |
| `termux-media-player` | Works | `play FILE`, `pause`, `resume`, `stop` and `info` through `termios media`, with Termux's messages ("Now Playing: song.mp3", "Status: Playing" with the track and position, "No track currently!"). As there, one track plays at a time. Playback pauses when Termios goes to the background. |
| `termux-media-scan` | Not possible yet | iOS has no shared media index for apps to add files to. |
| `termux-microphone-record` | Partial | `termios record` with Termios's "recording" alert and Stop button. It records in the foreground and returns when done, so `-q` is not supported. Termux's default limit is 15 minutes and `-l 0` means none; here both become 600 s, the most `termios record` takes. `-e`, `-b`, `-r` and `-c` are ignored; the file is AAC (`.m4a`) or WAV. `-i` prints `{"isRecording": false}`. |
| `termux-notification` | Partial | `-t`/`--title` and `-c`/`--content` (or stdin) always. Where `termios notify` is version 2 (asked once per run from `termios info`), also `-i`/`--id` (replaces a notification with the same id; characters other than letters, digits, `.`, `_` and `-` become `_`, the same way for `termux-notification-remove`), `--group`, `--priority min` or `low` (a passive notification), `--sound` (silent otherwise, as in Termux) and `--button1` to `--button3` with their actions: the buttons become a question's options, and a waiter in the background runs the chosen button's action with `sh -c`. `--ongoing` (iOS has no pinned notifications), `--action`, `--on-delete`, `--channel`, `--icon`, `--image-path`, LEDs, vibration patterns and media buttons are ignored with a note. With an older `termios notify`, only the title and content are used. |
| `termux-notification-remove` | Partial | `termios notify --remove ID` where `termios notify` is version 2; otherwise exits 1. |
| `termux-notification-list`, `-channel` | Not provided | An app can list only its own notifications. |
| `termux-open` | Works | URLs open with `termios open -a`; files with `termios open-in`, or the share sheet with `--send`. `--content-type` and `--chooser` are ignored. |
| `termux-open-url` | Works | `termios open`: `http` and `https` URLs. |
| `termux-saf-*` | Not provided | Folders from the Files app are mounted into the guest instead; ordinary file commands work on them. |
| `termux-sensor` | Partial | `-l` lists `Accelerometer`, `Gravity`, `Gyroscope`, `Magnetic Field`, `Pressure` and `Proximity`; `-s`, `-a`, `-n` and `-d` work, printing `{"NAME": {"values": [...]}}` per reading, continuously until interrupted unless `-n` gives a count, every second unless `-d` gives milliseconds (Termux's defaults). Values are converted to Termux's units (m/s² for acceleration, hPa for pressure, 0 or 5 cm for proximity, which iOS reports only as near or far). Names are Termios's own, not Android sensor names. |
| `termux-share` | Works | Termux's default action is `view`: a file opens in another app (`termios open-in`); `-a send` offers it in the share sheet; text from stdin is always shared. `-c` and `-d` are ignored. |
| `termux-sms-*` | Not possible | Apps cannot read or send text messages. |
| `termux-speech-to-text` | Works | `termios listen --partial`, on the device when the language allows: each partial result on its own line as it comes, then the final text, as Termux prints them. Listening stops after 10 seconds or at Stop, where Termux stops at a pause in the speech. |
| `termux-storage-get` | Works | The Files picker (`termios files`) opens, as Termux opens Android's file picker, and the picked file is written to `OUTPUT-FILE` (which may not be a directory). Photos reach it only once saved to Files. The picker's exit status passes through: 1 when it is cancelled. |
| `termux-telephony-*` | Not possible | Apps cannot place calls or read the cellular network or device identity. |
| `termux-toast` | Partial | Prints the text on the terminal (stderr): the least intrusive equivalent, where the user is already looking. Colours and position are ignored. |
| `termux-torch` | Works | `termios torch on` and `off`. |
| `termux-tts-engines` | Works | One engine, iOS's speech synthesis. |
| `termux-tts-speak` | Partial | `termios say`: `-l` with `-n` (language and region), `-r` (rate, 1.0 normal) and `-p` (pitch, 1.0 normal, 0.5 to 2.0 on iOS) work; `-e`, `-s` and `-v` (an Android engine, stream and variant) are ignored. |
| `termux-vibrate` | Works | `termios haptic -d`: a strong continuous vibration for `-d` milliseconds (default 1000, at most 5000); `-f` is how iOS haptics always play. |
| `termux-volume`, `termux-audio-info` | Not provided | `termios audio` reports the volume and route; iOS does not let apps set the volume. |
| `termux-wallpaper` | Not possible | Apps cannot set the wallpaper. |
| `termux-wifi-connectioninfo`, `-scaninfo`, `-enable` | Not possible | Wi-Fi details need an entitlement free accounts lack, and apps cannot scan or switch Wi-Fi; `termios network` shows interfaces and addresses. |

From Termux's own tools:

| Command | Status | What differs |
|---|---|---|
| `termux-setup-storage` | Partial | iOS has no shared storage to grant. It explains that and, where `termios files` exists, mounts a folder the user picks from the Files app at `~/storage/shared`. |
| `termux-info` | Works | Termios version, `termios info` and the Alpine release. |
| `termux-reload-settings` | Works | Nothing to reload; prints a message. |
| `termux-change-repo` | Works | Explains `/etc/apk/repositories`. |
| `termux-wake-lock`, `-unlock` | Works | Call `termios wake-lock` and `termios wake-unlock` where Termios ships them, otherwise `termios keepalive on` and `off`. |
| `pkg` | Partial | Runs Alpine's `apk`: `install`, `uninstall`, `reinstall` (`apk fix`), `update`, `upgrade` (update first), `search`, `show`, `list-installed`, `list-all`, `files` and `clean`. Package names follow Alpine, not Termux, for example `build-base` for build tools and `py3-pip` for pip. |

## Other conventions

| Termux | Termios |
|---|---|
| `$PREFIX` (`/data/data/com.termux/files/usr`) holds everything | A normal Alpine Linux root: `/usr`, `/etc` and `/home`; `$PREFIX` is not set, so scripts that use it need `${PREFIX:-/usr}`. |
| `~/storage/shared`, `downloads`, `dcim` from `termux-setup-storage` | Folders mounted from the Files app, anywhere you choose; `~/storage/shared` when mounted by `termux-setup-storage`. |
| `pkg` and `apt` | `apk`; `pkg` covers the common verbs. |
| `am` and `pm` to start activities and manage apps | Not available; `termios open -a` opens another app's URL scheme and `termios shortcut` runs a Shortcut. |
| `~/.termux/boot/` scripts at device start | iOS does not start apps at boot. Shortcuts personal automations can open Termios. |
| `~/.shortcuts/` and Termux:Widget | No home-screen widgets for scripts; `termios shortcut` runs a Shortcut from the guest. |
| Termux:Float, Termux:Styling | Terminal appearance is set in Termios's settings. |
