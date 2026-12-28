# Widgets and the Live Activity

Termios can show its [kept programs](KEEP.md) outside the app: on the Home
Screen and Lock Screen as widgets, and as a Live Activity on the Lock
Screen and in the Dynamic Island. They show state only. A tap opens
Termios; nothing on a widget answers a question, approves a permission, or
runs a command.

## The widget build

The widgets live in an app extension that only the widget build contains:
`Termios-widgets.ipa`, built by the IPA workflow from the same commit as
`Termios.ipa`. The plain `Termios.ipa`, the probe build, and the release IPA
leave the extension out.

Each app extension needs its own App ID (the identifier Apple registers for an
app) when the app is signed. With a free Apple ID, which allows a few App IDs
per week, the widget build costs one more than the plain build. Install it only
when the widgets are worth that. Without the extension, the two settings below
are not shown and nothing is written for widgets; the rest of Termios is the
same.

## Adding the widgets

1. Install `Termios-widgets.ipa` in place of `Termios.ipa` and open Termios
   once.
2. Touch and hold the Home Screen, tap **Edit** (or **+**), search for
   Termios, and choose a widget and a size. Lock Screen widgets are added
   from the Lock Screen's **Customize** screen.
3. For **Kept Session**, touch and hold the widget, tap **Edit Widget**, and
   choose the program. Without a choice the widget shows the first kept program.

The widgets fill in after Termios has been in front and then left, once a
program is kept (`termios keep NAME COMMAND`).

## What each widget shows

| Widget | Sizes | Shows | Tap |
|---|---|---|---|
| Kept Sessions | Small, medium; Lock Screen rectangular, inline, and circular (iOS 16 and later) | Every kept program, up to five rows: its name and whether it is running (attached or not), waiting for you, stopped, or ended. The circular one shows how many run. | Opens the sessions dashboard. On the medium size each row opens the dashboard at that program. |
| Kept Session | Medium, large; Lock Screen rectangular (iOS 17 and later) | One program: its name and state and, with **Show Session Text in Widgets** on, the question of a program that waits for you and the last lines of its screen (5 on medium, 12 on large). | Opens the sessions dashboard at that program. |

Text is monospaced and uses the app's colours (Termios Light and Termios
Dark, following the phone's appearance). States are a green dot for
running, a yellow one for stopped, and a grey one for ended or unknown.
Text size follows Dynamic Type up to the Large size. Tinted and accented
Home Screens and StandBy draw the widgets in the system's style.

## Live Activity

**Live Activity for Kept Sessions** (Settings > Terminal, off by default,
iOS 16.1 and later) shows how many kept programs run, the name of the one
with the most recent output, and whether that program is attached. It never
shows terminal text.

iOS starts a Live Activity only for an app in front. The activity therefore
starts while Termios is in front, or as Termios leaves, once a kept program is
known; a program first seen while Termios is in the background brings it at
the next return to Termios. It updates when the snapshot described below
changes, without push notifications. An activity iOS has ended after some hours
is replaced at the next return to Termios.

The activity ends when nothing kept runs, when the setting is turned off, when
Termios is closed normally, or when Linux is reset or another system is
started. After Termios was ended by iOS or by a crash, the activity ends at the
next start of Termios.

## Privacy

- **Show Session Text in Widgets** (Settings > Terminal, off by default):
  only with this on does the snapshot hold the last lines of running
  programs and the questions of programs that wait for you. Turning it off
  removes them from the snapshot at once.
- Names and text are marked privacy sensitive: iOS hides them where it
  hides such content, for example on a locked phone's Lock Screen widgets
  when the phone's settings ask for it.
- The snapshot file has complete data protection: it cannot be read while
  the phone is locked. A widget that cannot read it says **Unlock to see
  kept programs**.
- No link, picture, or colour on a widget comes from a Linux program. The
  only link a widget opens is `termios://kept`, optionally with
  `?name=NAME`. Termios accepts the name only when it is a valid kept
  program name in the last snapshot; the link then opens the sessions list
  and the [sessions dashboard](SESSIONS.md) with that program selected. It
  never starts, attaches, types, or runs anything. While a permission prompt
  or a Linux program's dialog is shown, the link waits until it is gone (at
  most five minutes, then it is dropped), so nothing opens under or over
  it. While another screen, such as Settings, is open, the link does
  nothing.

## Where the state comes from

Widgets cannot run code in the app, so Termios writes a snapshot file,
`widgets/snapshot.json`, into its app group container, and the widgets
read it. The snapshot holds, for each kept program: its name, its state
(`running`, `stopped`, `ended`, or `unknown`), whether it is attached, the
time of its last output, whether it waits for you (marked with
[`termios keep waiting`](KEEP.md#waiting-for-you)), and, only with the text
setting on, its question and its last lines.

Termios builds the snapshot by running `termios keep list --json` in the
guest and, with the text setting on, `termios keep screen NAME --lines 12`
for each running program. It does so only:

- when Termios goes to the background, and when it comes back;
- when the phone is unlocked;
- when either widget setting changes;
- every 15 minutes while Termios runs in the background and a kept program
  was running at the last look.

At most one refresh starts in any 10 seconds, none while the phone is
locked, and none unless a Termios widget is on a Home or Lock Screen or the
Live Activity is on. The file is written only when something a widget
draws changes (a new output time alone does not count), and only then are
the widgets asked to reload: iOS allows each app a limited number of widget
reloads a day.

The snapshot holds at most 12 programs, 12 lines per program, and 60 characters
per line (and per question), and the file is at most 16 KiB. Control
characters, escape sequences, bidirectional controls, and other invisible
characters are removed from the text before it is written, and the widgets
check every field again when they read the file.

## How stale data looks

Every widget shows the age of the snapshot, the time of the last change
Termios recorded (the small circular Lock Screen widget has no room for the
age and only dims). Fifteen minutes after that change, the widget dims and the
age turns yellow. iOS can stop Termios in the background at any time, so a
widget never claims a program is running now: it shows what Termios saw at
the time of the snapshot. When Termios closes normally, kept programs stop
with it and the widgets show them as stopped, the state `termios keep list`
gives them until they start again.

### On the Lock Screen and in StandBy

The snapshot file has complete data protection, so nothing can read it
while the phone is locked, the widgets included. A widget on the Lock
Screen or in StandBy therefore shows the state as of the last unlock, with
the age of that snapshot; it does not follow kept programs while the phone
stays locked. A widget that iOS redraws while the phone is locked shows
**Unlock to see kept programs** instead. After the next unlock, Termios
asks for the widgets to be drawn again when it runs; when it does not,
they try again within an hour.
