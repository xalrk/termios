# Dialogs, speech and haptics

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios dialog

```sh
termios dialog confirm [-T SECONDS] MESSAGE...
termios dialog input [-T SECONDS] [-d DEFAULT] MESSAGE...
termios dialog choose [-T SECONDS] MESSAGE OPTION...
termios dialog checkbox [-T SECONDS] MESSAGE OPTION...
termios dialog date [-T SECONDS] [-d YYYY-MM-DD] MESSAGE...
termios dialog time [-T SECONDS] [-d HH:MM] MESSAGE...
termios dialog counter [-T SECONDS] [-r MIN,MAX] [-d START] MESSAGE...
```

Shows a native alert, or for the last four forms a sheet, and waits for the
answer. The title is always "A Linux program asks", and Termios itself never
asks for permissions under that title. The message appears in the body,
shortened to 500 characters and without control or bidirectional formatting
characters, and choices are shortened to 100 characters. Pressing Return does
not answer Yes.

| Form | Result |
|---|---|
| `confirm` | Exit 0 for Yes, 1 for No. |
| `input` | Prints the entered text and exits 0; exits 1 on Cancel. `-d` fills in a default. |
| `choose` | Prints the chosen option and exits 0; exits 1 on Cancel. |
| `checkbox` | A switch for each option (at most 100). Prints the options switched on, one per line in the order given, and exits 0; nothing when none is on. Exits 1 on Cancel. |
| `date` | A calendar. Prints the date as `YYYY-MM-DD` and exits 0; exits 1 on Cancel. `-d` sets the date shown first (default today). |
| `time` | A time wheel. Prints the time as `HH:MM` on the 24-hour clock and exits 0; exits 1 on Cancel. `-d` sets the time shown first (default now). |
| `counter` | A number with minus and plus buttons that repeat while held. Prints the number and exits 0; exits 1 on Cancel. `-r` sets the range (default 0 to 100; either order; at most a million either side of zero) and `-d` the start (default the middle of the range). |

The sheets cannot be swiped away: Cancel or OK closes them, and OK becomes
enabled a moment after the sheet appears, so a tap meant for something that
was on the screen before does not answer it. The same rules as for alerts
apply to the sheets: one dialog at a time (status 6 while another command
shows a sheet or alert), the Dialogs permission (`dialog`) with its rate of
10 a minute, and a pause of a minute after three dialogs within a minute were
cancelled or left unanswered.

The command exits 3 when Termios is not in the foreground. It dismisses the
alert or sheet and exits 4 when no answer arrives within `-T SECONDS`
(default 600). A value given to `-d` or `-r` that is not valid for the form,
or `-r` with another form, is a usage error (status 2).

```sh
if termios dialog confirm "Delete build output?"; then rm -rf build; fi
name=$(termios dialog input -d world "Name to greet") && echo "hello $name"
day=$(termios dialog date -d 2027-01-15 "Start date") || exit 1
termios dialog checkbox "Run which checks?" lint unit e2e | while read -r check; do make "$check"; done
copies=$(termios dialog counter -r 1,20 -d 2 "How many copies?")
```

## termios say

```sh
termios say [-n] [-r RATE] [-p PITCH] [-l LANGUAGE] [-v VOICE] [TEXT...]
termios say --stop
```

Speaks the text, or the text read from stdin when no `TEXT` is given, with the
system voice. `RATE` runs from 0.0 (slowest) to 1.0 (fastest), default 0.5.
`PITCH` runs from 0.5 to 2.0, default 1.0. `LANGUAGE` is a code such as
`en-US` or `fr-FR`; an unknown code is a usage error, and so is empty text.
`VOICE` is a voice's identifier or name as
[`termios voices`](media.md#termios-record-termios-listen-termios-voices)
lists them (a name ignoring case; with `-l`, a voice of that language); an
unknown voice is a usage error.

Speech plays even with the silent switch on, and lowers other audio while it
lasts. Text from several commands is queued and spoken in turn. The command
waits until its speech ends and exits 0, or 1 when the speech was interrupted
or audio could not start; `-n` returns at once. `termios say --stop` ends all
speech at once, queued speech included, and each command that was waiting for
its speech exits 1. Speech needs Termios in the foreground: the command exits
3 otherwise, and speech stops when Termios moves to the background.

## termios toast

```sh
termios toast [-s] [-b COLOR] [-c COLOR] [-g top|middle|bottom] [--] TEXT...
```

Shows `TEXT` in a banner inside Termios for 3.5 seconds, or 2 with `-s`. The
banner has the look of the notice for arriving files and the caption "From a
Linux program". `-g` places it at the top, in the middle (the default), or at
the bottom, always below the banner a program using the camera or the
microphone shows.

`-b` sets the background and `-c` the text colour, as `#RRGGBB`, `#AARRGGBB`,
or one of the names Android knows (`black`, `darkgray`, `gray`, `lightgray`,
`white`, `red`, `green`, `blue`, `yellow`, `cyan`, `magenta`, `aqua`,
`fuchsia`, `lime`, `maroon`, `navy`, `olive`, `purple`, `silver`, `teal`, and
the `grey` spellings); another value keeps the default, with a note on
standard error. Both colours are drawn opaque, whatever alpha `#AARRGGBB`
gives. A text colour whose contrast with the background is below 3:1 gives way
to black or white, whichever reads better, with a note. The caption keeps the
system's colours on a strip of its own.

Control and bidirectional formatting characters are removed from the text,
which is cut to 6 lines and 300 characters. A newer toast replaces one still
shown; the banner takes no taps, and VoiceOver reads it with its caption.

The command needs the `dialog` permission, like `termios dialog`, and Termios
in front: when Termios is not in front, it exits 3 and shows nothing. While a
sheet, an alert, or a permission prompt is showing, it exits 6 and shows
nothing, so a toast never covers what the person is asked to confirm. A usage
error (no text, an unknown `-g`) exits 2.

## termios haptic

```sh
termios haptic [light|medium|heavy|success|warning|error]
termios haptic -d MS [light|medium|heavy]
```

Plays an impact (`light`, `medium`, `heavy`; default `medium`) or notification
(`success`, `warning`, `error`) haptic pattern. `-d MS` (`--duration MS`)
vibrates continuously for MS milliseconds, 1 to 5000, as strongly as
`light`, `medium` (the default), or `heavy`, through Core Haptics; the command
returns while the vibration plays, and exits 1 on a device without a haptic
engine. A new `-d` replaces a vibration still playing. All `-d` vibrations
together last at most 5 seconds in any 10 seconds, so no program keeps the
phone vibrating without a break: a longer request is cut (with a message on
standard error), and one with nothing left of that budget exits 1.
Haptics play only while Termios is in the foreground; otherwise the command
exits 3.
