# Termux compatibility

Scripts and tools written for Termux on Android call `termux-*` commands from
the Termux:API package and `pkg` from Termux's tools. TermiOS installs
commands with the same names and command lines, so many of those scripts run
unchanged in the guest. Each one translates the Termux options and output
format to a [`termios` subcommand](GUEST_COMMANDS.md).

They are POSIX shell scripts: `/usr/local/share/termios/termux-compat.sh`
holds them all, and `/usr/local/bin/termux-NAME` (and `/usr/local/bin/pkg`)
are small launchers for it. TermiOS writes these files at every start while
they still carry their `TermiOS-managed` line; a file of the same name that
you wrote yourself is never replaced. `termux-clipboard-get` and
`termux-clipboard-set` come with the terminal's clipboard commands, and
keep-alive has its own commands, so they are not part of this set.

Rules the commands follow:

- Exit statuses pass through from `termios`: 0 success, 1 cancelled or
  refused, 2 usage error, 3 TermiOS not in the foreground, 4 timeout, 6
  another sheet or alert in the way. A command that cannot work on iOS
  prints one line to stderr saying why and exits 1.
- JSON output uses Termux's field names. A field iOS cannot provide is
  `null`; nothing is filled in with a made-up value.
- Options iOS has no equivalent for are accepted and ignored, with a note on
  stderr, so a script does not stop on them.

## Commands

| Command | Status | What differs |
|---|---|---|
| `termux-battery-status` | Partial | `percentage` and `status` (`CHARGING`, `FULL`, `DISCHARGING`, `UNKNOWN`) are real. `plugged` is `UNPLUGGED` or `null` (iOS does not say whether power comes from AC, USB or wireless); `health`, `temperature` and `current` are `null`. |
| `termux-brightness` | Partial | `0`–`255` sets the brightness (iOS applies it while TermiOS is in front). `auto` fails: automatic brightness is a Settings switch. |
| `termux-call-log` | Not possible | Apps cannot read the call history. |
| `termux-camera-info` | Not provided | No camera listing command exists. |
| `termux-camera-photo` | Partial | `termios camera`: the system camera view opens and the user takes the picture. `-c` cannot pick a camera (the user switches in the view). The file is JPEG, or PNG when named `.png`; a name without either gets `.jpg` added. |
| `termux-clipboard-get`, `-set` | Works | Installed with the terminal's clipboard commands. |
| `termux-contact-list` | Not possible | Apps cannot list all contacts here; `termios contacts` returns the ones the user picks. |
| `termux-dialog` | Partial | `confirm`, `text` (the default), `radio`, `sheet` and `spinner` (choices from `-v a,b,c`) work, with Termux's `{"code": -1, "text": ...}` result (`index` for the choices, `code` -2 on cancel). `checkbox`, `counter`, `date`, `speech` and `time` exit 2 with a message; `-l` lists both groups. `-m`, `-n` and `-p` (multi-line, numeric, password input) are ignored. |
| `termux-download` | Partial | A background download with `termios download`, into `~/storage/downloads` when it exists, otherwise the current directory, named after the URL; `-t` and `-d` are ignored. The command waits for the download. |
| `termux-fingerprint` | Partial | `termios auth -b`: Face ID or Touch ID after TermiOS's own confirmation alert. Result `auth_result` is `AUTH_RESULT_SUCCESS`, `AUTH_RESULT_FAILURE` or `AUTH_RESULT_UNKNOWN`, with `errors`; `failed_attempts` is `null` (iOS does not report it). |
| `termux-infrared-*`, `termux-nfc`, `termux-usb` | Not possible | No API for this hardware. |
| `termux-job-scheduler` | Not provided | iOS has no exact background scheduling; see keep-alive and Shortcuts automations. |
| `termux-keystore` | Not provided | Termux's keystore creates and uses asymmetric keys (sign, verify) inside Android's keystore. `termios secret` stores secret values instead, a different thing; mapping one onto the other would mislead. |
| `termux-location` | Partial | Reads `/dev/location`: `latitude` and `longitude` are real, the other fields (`altitude`, `accuracy`, `vertical_accuracy`, `bearing`, `speed`, `elapsedMs`, `provider`) are `null`. `-p` is ignored; `-r updates` prints one object per position. |
| `termux-media-player`, `termux-media-scan` | Not possible yet | No media player command exists. |
| `termux-microphone-record` | Partial | `termios record` with TermiOS's "recording" alert and Stop button. It records in the foreground and returns when done, so `-q` is not supported; `-l` is capped at 600 s (default 600). Encoder options are ignored; the file is AAC (`.m4a`) or WAV. `-i` prints `{"isRecording": false}`. |
| `termux-notification` | Partial | `-t` title and `-c` content (or stdin). `-i`, `--priority`, `--ongoing`, buttons, actions, LEDs, images and sounds are ignored with a note: notifications cannot yet be replaced or removed by id. |
| `termux-notification-remove` | Not possible yet | Exits 1: removal by id is not available. |
| `termux-notification-list`, `-channel` | Not provided | An app can list only its own notifications. |
| `termux-open` | Works | URLs open with `termios open -a`; files with `termios open-in`, or the share sheet with `--send`. `--content-type` and `--chooser` are ignored. |
| `termux-open-url` | Works | `termios open`: `http` and `https` URLs. |
| `termux-saf-*` | Not provided | Folders from the Files app are mounted into the guest instead; ordinary file commands work on them. |
| `termux-sensor` | Partial | `-l` lists `Accelerometer`, `Gravity`, `Gyroscope`, `Magnetic Field`, `Pressure` and `Proximity`; `-s`, `-a`, `-n` and `-d` work, printing `{"NAME": {"values": [...]}}` per reading. Values are converted to Termux's units (m/s² for acceleration, hPa for pressure, 0 or 5 cm for proximity, which iOS reports only as near or far). Names are TermiOS's own, not Android sensor names. |
| `termux-share` | Works | `termios share` for files or stdin; `-a view` and `-a edit` open the file in another app. `-c` and `-d` are ignored. |
| `termux-sms-*` | Not possible | Apps cannot read or send text messages. |
| `termux-speech-to-text` | Works | `termios listen`, on the device when the language allows; prints the recognised text. |
| `termux-storage-get` | Partial | Only the photo picker is available to commands, so it returns a photo or video, not any file. |
| `termux-telephony-*` | Not possible | Apps cannot place calls or read the cellular network or device identity. |
| `termux-toast` | Partial | Prints the text on the terminal (stderr): the least intrusive equivalent, where the user is already looking. Colours and position are ignored. |
| `termux-torch` | Works | `termios torch on` and `off`. |
| `termux-tts-engines` | Works | One engine, iOS's speech synthesis. |
| `termux-tts-speak` | Partial | `termios say`: `-l` with `-n` (language and region) and `-r` (rate, 1.0 normal) work; `-e`, `-p`, `-s` and `-v` are ignored. |
| `termux-vibrate` | Partial | A strong haptic tap; iOS plays fixed patterns, so `-d` cannot set a duration, and `-f` is ignored. |
| `termux-volume`, `termux-audio-info` | Not provided | `termios audio` reports the volume and route; iOS does not let apps set the volume. |
| `termux-wallpaper` | Not possible | Apps cannot set the wallpaper. |
| `termux-wifi-connectioninfo`, `-scaninfo`, `-enable` | Not possible | Wi-Fi details need an entitlement free accounts lack, and apps cannot scan or switch Wi-Fi; `termios network` shows interfaces and addresses. |

From Termux's own tools:

| Command | Status | What differs |
|---|---|---|
| `termux-setup-storage` | Partial | iOS has no shared storage to grant. It explains that and, where `termios files` exists, mounts a folder the user picks from the Files app at `~/storage/shared`. |
| `termux-info` | Works | TermiOS version, `termios info` and the Alpine release. |
| `termux-reload-settings` | Works | Nothing to reload; prints a message. |
| `termux-change-repo` | Works | Explains `/etc/apk/repositories`. |
| `termux-wake-lock`, `-unlock` | Elsewhere | Keep-alive has its own commands. |
| `pkg` | Partial | Runs Alpine's `apk`: `install`, `uninstall`, `reinstall` (`apk fix`), `update`, `upgrade` (update first), `search`, `show`, `list-installed`, `list-all`, `files` and `clean`. Package names follow Alpine, not Termux, for example `build-base` for build tools and `py3-pip` for pip. |

## Other conventions

| Termux | TermiOS |
|---|---|
| `$PREFIX` (`/data/data/com.termux/files/usr`) holds everything | A normal Alpine Linux root: `/usr`, `/etc` and `/home`; `$PREFIX` is not set, so scripts that use it need `${PREFIX:-/usr}`. |
| `~/storage/shared`, `downloads`, `dcim` from `termux-setup-storage` | Folders mounted from the Files app, anywhere you choose; `~/storage/shared` when mounted by `termux-setup-storage`. |
| `pkg` and `apt` | `apk`; `pkg` covers the common verbs. |
| `am` and `pm` to start activities and manage apps | Not available; `termios open -a` opens another app's URL scheme and `termios shortcut` runs a Shortcut. |
| `~/.termux/boot/` scripts at device start | iOS does not start apps at boot. Shortcuts personal automations can open TermiOS. |
| `~/.shortcuts/` and Termux:Widget | No home-screen widgets for scripts; `termios shortcut` runs a Shortcut from the guest. |
| Termux:Float, Termux:Styling | Terminal appearance is set in TermiOS's settings. |
