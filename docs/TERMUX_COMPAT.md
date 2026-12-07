# Termux compatibility

Scripts and tools written for Termux on Android call `termux-*` commands from
the Termux:API package and `pkg` from Termux's tools. Termios installs
commands with the same names and command lines, so many of those scripts run
unchanged in the guest. Each one translates the Termux options and output
format to a [`termios` subcommand](GUEST_COMMANDS.md). Every one of the 57
commands of Termux:API's script set is installed, so a Termux script never
stops at a command that is not found: the command works, or it says why not.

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
  the foreground, 4 timeout, 6 another sheet or alert in the way.
- A command that cannot work prints one line to stderr saying why and exits
  1. The line starts with `termux-NAME: not possible on iOS:` when iOS does
  not allow it, and with `termux-NAME: not provided in Termios:` when iOS
  would allow it and Termios does not offer it; the rest of the line names
  what to use instead, where there is something.
- JSON output uses Termux's field names. Where Termux leaves a field out when
  it has no value (`termux-battery-status`), so does Termios; elsewhere a
  value iOS cannot provide is `null`. Nothing is filled in with a made-up
  value.
- Options iOS has no equivalent for are accepted and ignored, with a note on
  stderr, so a script does not stop on them.

## Commands

| Command | Status | What differs |
|---|---|---|
| `termux-api-start`, `termux-api-stop` | Works | Termux starts and stops a service of its API app with these. The `termios` commands need no service, so both do nothing and exit 0. |
| `termux-audio-info` | Partial | From `termios audio`: `PROPERTY_OUTPUT_SAMPLE_RATE` (a string, as in Termux) and `AUDIOTRACK_SAMPLE_RATE` are the output's sample rate, and `BLUETOOTH_A2DP_IS_ON` and `WIREDHEADSET_IS_CONNECTED` follow the current output route (Bluetooth A2DP, wired headphones). iOS reports no buffer sizes, so `PROPERTY_OUTPUT_FRAMES_PER_BUFFER` and `AUDIOTRACK_BUFFER_SIZE_IN_FRAMES` are `null`, and the low-latency and power-saving fields are left out, as Termux leaves them out when they equal the plain ones. |
| `termux-battery-status` | Partial | `percentage` and `status` (`CHARGING`, `FULL`, `DISCHARGING`, `UNKNOWN`) are given; `plugged` only as `UNPLUGGED`, since iOS does not say whether power comes from AC, USB or wireless. `health`, `present`, `technology`, `temperature`, `voltage`, `current`, `current_average` and `level` are left out, as Termux leaves out fields it has no value for. |
| `termux-brightness` | Partial | `0`–`255` sets the brightness (iOS applies it while Termios is in front). `auto` fails: automatic brightness is a Settings switch. |
| `termux-call-log` | Not possible | Apps cannot read the call history. |
| `termux-camera-info` | Partial | `termios camera --list`: id `0` for the back camera and `1` for the front one, with `facing`; Android's details (output sizes, focal lengths, capabilities) are not reported. `termios camera --list` itself lists every lens with its type. |
| `termux-camera-photo` | Partial | `termios camera`: the system camera view opens and the user takes the picture. `-c 1` opens the front camera and `-c 0` (the default) the back one; another id is ignored with a message. The file is JPEG under the given name, except PNG for a name ending in `.png`. |
| `termux-clipboard-get`, `termux-clipboard-set` | Works | Installed with the terminal's clipboard commands. |
| `termux-contact-list` | Not provided | iOS lets an app with the Contacts permission read the whole address book. Termios does not ask for that, for privacy: `termios contacts` returns only the contacts the user picks. |
| `termux-dialog` | Partial | `confirm`, `text` (the default), `radio`, `sheet`, `spinner`, `checkbox` (choices from `-v a,b,c`), `counter` (`-r MIN,MAX,START`, default 0,100,50), `date` and `time` work, with Termux's result: `{"code": -1, "text": ...}` for OK, `index` for the single choices, `values` (each with `index` and `text`) and a `text` such as `"[a, c]"` for `checkbox`, `confirm` answering `"yes"` with code -1 or `"no"` with code -2, and code -2 with empty text on cancel. `date` gives the date in the form of Java's `Date.toString()` at midnight, or in the `-d` pattern (the `SimpleDateFormat` letters y, M, d, E, H, h, m, s, a, z and Z, and quoted text); `time` gives `HH:MM`. `speech` listens with `termios listen` (its "recording" alert, up to 10 seconds) and gives the transcript. `-l` lists the widgets as text, as Termux does. `-m`, `-n` and `-p` (multi-line, numeric, password input) are ignored with a note. |
| `termux-download` | Partial | A background download with `termios download`, to `-p PATH` or else into `~/storage/downloads` when it exists, otherwise the current directory, named after the URL; `-t` and `-d` (the title and description of Android's download notification) are ignored with a note. Unlike Termux, the command waits for the download. |
| `termux-fingerprint` | Partial | `termios auth -b`: Face ID or Touch ID after Termios's own confirmation alert, with the `-t` title. Result `auth_result` is `AUTH_RESULT_SUCCESS`, `AUTH_RESULT_FAILURE` or `AUTH_RESULT_UNKNOWN`, with `errors`; `failed_attempts` is `null` (iOS does not report it). `-d`, `-s` and `-c` (description, subtitle and cancel label) are ignored with a note. |
| `termux-infrared-frequencies`, `termux-infrared-transmit`, `termux-nfc`, `termux-usb` | Not possible | No API for this hardware. |
| `termux-job-scheduler` | Partial | Jobs for [`termios jobd`](JOB_SPOOL.md), named `termux-job-ID`: with `--period-ms` a schedule (`termios job schedule add --every`, at least every 60 seconds; Android allows 15 minutes), without it a job queued at once. `--pending`, `--cancel` and `--cancel-all` list and remove them. Jobs run only while Termios runs and `termios jobd` is started (`termios service enable jobd`), and need `apk add python3`; the conditions (`--network`, `--charging` and the like) are ignored with a note, and a schedule always persists. |
| `termux-keystore` | Not provided | Termux's keystore creates and uses asymmetric keys (sign, verify) inside Android's keystore. `termios secret` stores secret values instead, a different thing; mapping one onto the other would mislead. |
| `termux-location` | Works | `termios location`: `latitude`, `longitude`, `altitude`, `accuracy`, `vertical_accuracy`, `bearing` (the course), `speed` and `elapsedMs` (the age of the position) come from iOS, each `null` where iOS has no value; `provider` is always `null`, since iOS does not say which source gave a position. `-r once`, `last` and `updates` work as in Termux, except that `last` takes a known position only up to 5 minutes old and otherwise waits for a new one; `-p` is ignored with a note. Needs the `location` permission, off by default. |
| `termux-media-player` | Works | `play FILE`, `pause`, `resume`, `stop` and `info` through `termios media`, with Termux's messages ("Now Playing: song.mp3", "Status: Playing" with the track and position, "No track currently!"). As there, one track plays at a time, `play` without a file resumes, and without a command, or with `help`, the command prints its usage. Playback pauses when Termios goes to the background. |
| `termux-media-scan` | Not provided | iOS has no shared media index for apps to add files to. Its counterpart for pictures and videos is the Photos library: `termios share FILE`, then Save Image or Save Video, puts one there, as the command's message says. |
| `termux-microphone-record` | Partial | `termios record` with Termios's "recording" alert and Stop button. It records in the foreground and returns when done, so `-q` is not supported. Termux's default limit is 15 minutes and `-l 0` means none; here both become 600 s, the most `termios record` takes. `-d` records with the defaults, as in Termux. `-e`, `-b`, `-r` and `-c` are ignored with a note; the file is AAC (`.m4a`) or WAV. `-i` prints `{"isRecording": false}`. |
| `termux-notification` | Partial | `-t`/`--title` and `-c`/`--content` (or stdin) always. Where `termios notify` is version 2 (asked once per run from `termios info`), also `-i`/`--id` (replaces a notification with the same id; characters other than letters, digits, `.`, `_` and `-` become `_`, the same way for `termux-notification-remove`), `--group`, `--priority min` or `low` (a passive notification), `--sound` (silent otherwise, as in Termux) and `--button1` to `--button3` with their actions: the buttons become a question's options, and a waiter in the background runs the chosen button's action with `sh -c`. `--ongoing` (iOS has no pinned notifications), `--alert-once`, `--type`, `--action`, `--on-delete`, `--channel`, `--icon`, `--image-path`, LEDs, vibration patterns and media buttons are ignored with a note. With an older `termios notify`, only the title and content are used. |
| `termux-notification-channel` | Not possible | iOS has no notification channels: each app has one entry in Settings. `termux-notification --group` groups notifications, and `--priority low` or `min` delivers them quietly. |
| `termux-notification-list` | Not possible | An app can read only its own notifications, not those of other apps; `termios notify --list` lists Termios's. |
| `termux-notification-remove` | Partial | `termios notify --remove ID` where `termios notify` is version 2; otherwise exits 1. |
| `termux-open` | Works | URLs open with `termios open -a`; files with `termios open-in`, or the share sheet with `--send`. `--content-type` and `--chooser` are ignored with a note. |
| `termux-open-url` | Works | `termios open`: `http` and `https` URLs. |
| `termux-saf-create`, `termux-saf-dirs`, `termux-saf-ls`, `termux-saf-mkdir`, `termux-saf-read`, `termux-saf-rm`, `termux-saf-stat`, `termux-saf-write` | Partial | Android's storage access framework names documents with `content://` URIs. Here the folders mounted from the Files app take its place, and a document is named by its path under one of them, such as `/mnt/Termios/notes.txt`. `termux-saf-dirs` lists the mounted folders (`termios mounts list`); it and `termux-saf-ls` and `termux-saf-stat` print Termux's entries: `name`, `type` (`vnd.android.document/directory` for a folder, otherwise from the name's extension), `uri` (the path), `last_modified` in milliseconds and, for a file, `length`. `termux-saf-read` writes a file to stdout and `termux-saf-write` replaces the contents of an existing file with stdin. `termux-saf-create` and `termux-saf-mkdir` print the new path, numbering the name (`notes (1).txt`) when it is taken, as Android does; `-t` is ignored with a note. `termux-saf-rm` removes a file or a folder with its contents, and exits 2 when there is none, as in Termux; a symbolic link is removed as a link, never what it points to. Every path is resolved, `..` and symbolic links included, and has to stay inside a mounted folder (for `termux-saf-rm`, the folder that holds the last name); any other path, or a `content://` URI, exits with a message, and a mounted folder itself is not removed, also one mounted inside another. |
| `termux-saf-managedir` | Not provided | Folders are mounted from the Files app instead: `termios files -d` (or Settings > Mounts) mounts one and prints its path, which the other `termux-saf-*` commands take, as the command's message says. |
| `termux-sensor` | Partial | `-l` lists `Accelerometer`, `Gravity`, `Gyroscope`, `Magnetic Field`, `Pressure` and `Proximity`; `-s`, `-a`, `-n` and `-d` work, printing `{"NAME": {"values": [...]}}` per reading, continuously until interrupted unless `-n` gives a count, every second unless `-d` gives milliseconds (Termux's defaults). Values are converted to Termux's units (m/s² for acceleration, hPa for pressure, 0 or 5 cm for proximity, which iOS reports only as near or far). Names are Termios's own, not Android sensor names. `-c` (Termux's clean-up of sensors left on) exits 0: nothing stays on between readings here. |
| `termux-share` | Works | Termux's default action is `view`: a file opens in another app (`termios open-in`); `-a send` offers it in the share sheet; text from stdin is always shared. `-t TITLE` becomes the subject where the receiving app uses one (`termios share -t`). `-c` and `-d` (the content type and the default receiver) are ignored with a note. |
| `termux-sms-inbox`, `termux-sms-list` | Not possible | Apps cannot read text messages. |
| `termux-sms-send` | Not provided | iOS does not let an app send a text message itself; it can only open a prefilled message that the user sends, which Termios does not offer. `termux-open sms:NUMBER` opens Messages with the recipient. |
| `termux-speech-to-text` | Works | `termios listen --partial`, on the device when the language allows: each partial result on its own line as it comes, then the final text, as Termux prints them. Listening stops after 10 seconds or at Stop, where Termux stops at a pause in the speech. |
| `termux-storage-get` | Works | The Files picker (`termios files`) opens, as Termux opens Android's file picker, and the picked file is written to `OUTPUT-FILE` (which may not be a directory). Photos reach it only once saved to Files. The picker's exit status passes through: 1 when it is cancelled. |
| `termux-telephony-call` | Partial | `termios open -a tel:NUMBER`, as `termux-open tel:NUMBER` does: iOS shows the number and asks before it calls, where Termux calls at once. `NUMBER` may hold digits, a leading `+`, spaces and hyphens (spaces and hyphens are dropped), at most 32 characters without them; anything else exits 1 with a message. A number with `*` or `#` (a service code such as `*21#`) exits 1 with "iOS does not dial service codes from a link": the Phone app does not dial such a `tel:` link. |
| `termux-telephony-cellinfo`, `termux-telephony-deviceinfo` | Not possible | Apps cannot read the cellular network or the device identity. |
| `termux-toast` | Partial | Prints the text on the terminal (stderr): the least intrusive equivalent, where the user is already looking. `-s` (short), the colours and the position are ignored with a note. |
| `termux-torch` | Works | `termios torch on` and `off`. |
| `termux-tts-engines` | Works | One engine, iOS's speech synthesis. |
| `termux-tts-speak` | Partial | `termios say`: `-l` with `-n` (language and region), `-r` (rate, 1.0 normal) and `-p` (pitch, 1.0 normal, 0.5 to 2.0 on iOS) work; `-e`, `-s` and `-v` (an Android engine, stream and variant) are ignored with a note. |
| `termux-vibrate` | Works | `termios haptic -d`: a strong continuous vibration for `-d` milliseconds (default 1000, at most 5000); `-f` is how iOS haptics always play. |
| `termux-volume` | Partial | Without arguments, `[{"stream": "music", "volume": V, "max_volume": 100}]`: iOS has one output volume (from `termios audio`), given here in percent; Android's other streams are left out. `termux-volume STREAM VOLUME` exits 1, since iOS does not let apps set the volume. |
| `termux-wallpaper` | Not possible | Apps cannot set the wallpaper. |
| `termux-wifi-connectioninfo`, `termux-wifi-enable`, `termux-wifi-scaninfo` | Not possible | Wi-Fi details need an entitlement free accounts lack, and apps cannot scan or switch Wi-Fi; `termios network` shows interfaces and addresses. |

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
| `~/.termux/boot/` scripts at device start | iOS does not start apps at boot. `termios service enable NAME` starts a service whenever Linux starts in Termios ([Services](JOB_SPOOL.md#services)), and a Shortcuts automation can run a guest command with Run Command ([Shortcuts](SHORTCUTS.md)). |
| `~/.shortcuts/` and Termux:Widget | No widget lists scripts. Termios adds Run Command, Run Script File, Open Terminal with Command and Queue Job to the Shortcuts app ([Shortcuts](SHORTCUTS.md)), so a shortcut on the Home Screen, in the Shortcuts widget or on the Action button runs a guest script. Termios's own widgets show the state of kept programs and open the app ([Widgets](WIDGETS.md)). |
| termux-services (`sv up`, `sv down`, `sv-enable`) | `termios service add`, `start`, `stop` and `enable` ([Services](JOB_SPOOL.md#services)); [Server services](JOB_SPOOL.md#server-services) has ready-made definitions for Redis, nginx and PostgreSQL. |
| Termux:Float, Termux:Styling | Terminal appearance is set in Termios's settings. |
