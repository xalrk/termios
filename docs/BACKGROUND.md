# Background work

iOS suspends an app a few seconds after it leaves the foreground or the phone
locks. A suspended app gets no processor time, so every guest process stops:
a build pauses, a test run stops mid-way, network connections time out. When
the app is opened again the processes continue where they stopped, unless iOS
terminated the app in the meantime, which ends them for good.

Termios is installed with a free developer account, so the remote
notifications, extensions and entitlements that other apps use for this are
not available. What remains is a set of background modes, each meant for a
purpose other than running a Linux system, plus a few system services. This
page describes each one, what it costs, how Termios combines them, and what
to expect. The commands are `termios keepalive`, `termios busy` and
`termios notify`; `termios keepalive` and `termios notify` are the same
commands in subcommand form (see [Guest commands](GUEST_COMMANDS.md)).

```sh
termios keepalive on                 # keep running in the background (mode auto)
termios busy run -- make -j4         # hold the app only while the build runs, notify when done
termios notify --ask "Deploy?" --option yes --option no --wait 600
termios keepalive status             # what is holding the app, and since when
```

## Mechanisms

| Mechanism | Mode name | Keeps the app running | Visible to the user | Main limits |
|---|---|---|---|---|
| Location updates | `location` | Yes, indefinitely | Location indicator in the status bar | Needs location permission; battery |
| Silent audio session | `audio` | Yes, while the session plays | Nothing | Stopped by calls, alarms and Siri; restarted afterwards |
| Continued processing task (iOS 26 and later) | `continued` | While a busy job runs | A system progress view with a stop button | Starts only in the foreground; the system may end it |
| Background task | (always used) | About 30 seconds | Nothing | Short |
| Scheduled launches | `schedule` | Seconds to minutes, when the system chooses | Nothing | Timing is never guaranteed |
| Picture in Picture | (not offered) | See below | A floating window | Needs a user action to start |

### Location

Keeping the app alive with location does not give guest programs the
coordinates: reading `/dev/location` is a separate permission, off at every
launch. Opening the device fails with `Permission denied` (`EACCES`) until
`termios keepalive location-data on` is confirmed with a tap on an alert in
Termios; it then lasts until the app quits. `location-data off` withdraws it
at once, also from programs that already have the device open: their reads
fail with `EIO`. A program reading `/dev/location` gets updates while Termios
is on screen or kept alive for another reason; it never keeps the app running
in the background by itself, so the battery and thermal releases, `mode off`
and safe mode stop location in the background whatever programs read. A
permission broker can take over this decision.

With location updates running, iOS keeps an app with the `location`
background mode alive in the background. Termios sets the updates up the way
Apple suggests for background use:

- automatic pausing is off. With pausing on, iOS stops updates when the phone
  lies still, and an app with when-in-use permission then receives no more
  updates and is suspended until it is opened again: the usual case of a phone
  on a desk during a long build;
- the accuracy is three kilometres and there is no distance filter while only
  the keep-alive uses location, so the GPS stays off and the position comes
  from cell towers and Wi-Fi. While a guest program has `/dev/location` open,
  accuracy is raised to the best available and lowered again when it closes;
- on iOS 17 and later a `CLBackgroundActivitySession` is held. Apple documents
  it as what lets an app with when-in-use permission keep receiving updates
  in the background. It has to be started while the app is in the foreground
  and with permission, so Termios creates it at the next return to the
  foreground when either is missing, and `status` says
  `waiting for Termios in the foreground` meanwhile.

The status bar shows the location indicator while it runs. With
`termios keepalive set location-accuracy 100m` the keep-alive asks for a
hundred metres instead: some developers report that iOS 16.4 and later can
suspend apps that ask for low accuracy, so this setting exists for devices
where the gap log shows suspensions with the reduced setting.

`termios keepalive on` with mode `location` exits 1 with a message when
location permission is denied or restricted, and prints `location: waiting
for permission` while the prompt is open.

#### Location permission

Termios asks iOS for the least location permission that does the job, and
only while it is on screen, where iOS shows its prompts:

- Reading the location (`termios location`, a program reading
  `/dev/location`) and turning on the keep-alive with location ask for
  **While Using** (Allow While Using App).
- The keep-alive asks for **Always** only when location is chosen explicitly
  (not through `auto`) together with `set persist on`, and only once While
  Using has been given. iOS shows that second prompt at most once; after that,
  Always can only be chosen in Settings > Privacy & Security > Location
  Services > Termios.

What While Using covers, with the `location` background mode that Termios
has, as Apple's documentation for `requestWhenInUseAuthorization`,
`allowsBackgroundLocationUpdates` and `CLBackgroundActivitySession` describes
it:

| Use | While Using | Needs Always |
|---|---|---|
| `termios location` or a program reading `/dev/location` while Termios is on screen | Works | |
| A program reading `/dev/location` while the keep-alive holds Termios in the background | Works: updates started on screen go on in the background | |
| The location keep-alive turned on while Termios is on screen, then the app leaves the screen | Works: updates go on in the background, with the location indicator; on iOS 17 and later the background session is held | |
| The location keep-alive started while Termios is not on screen: a launch in the background with `persist on`, `termios keepalive on location` from a Shortcuts action or a remote login while Termios is in the background, the end of a battery or thermal release in the background | Waits: iOS refuses to start location updates in the background, so they start at the next return to the foreground | Starts at once |

Earlier versions asked for Always at the first use. iOS answers that request
with its While Using prompt and treats "Allow While Using App" as a
provisional Always, which also let the location keep-alive start in the
background. Now a start in the background waits for the foreground unless
Always was given; `termios keepalive status` shows the permission (`when in
use` or `always`), and `termios keepalive doctor` counts location as
protecting the app only while updates arrive. Audio, in mode `both` or `auto`,
covers such a start meanwhile.

### Audio

An app with the `audio` background mode keeps running while its audio
session is active and playing. Termios plays silence through an audio engine:

- the session uses the playback category with the option to mix with other
  audio, so music or podcasts from other apps keep playing and Termios does
  not appear in the lock screen's playback controls. Mixing also lets the
  session start again from the background, where iOS refuses a session that
  would interrupt others;
- a phone call, an alarm or Siri interrupts the session. Termios restarts it
  when the interruption ends, when the app returns to the foreground, and from
  a check every 15 seconds that also catches a reset of the system's media
  services, a change of output route, and another part of the app changing the
  shared session (for example `termios say`). iOS does not promise an end
  notice for every interruption: while the session is interrupted, nothing
  else holds the app unless another mechanism runs;
- Apple's engineers describe playing silence to stay alive as not a supported
  technique. It works through the background mode, the App Store rule against
  it does not apply to a sideloaded app, and its behaviour can change with any
  iOS update. `status` shows when the engine last rendered audio.

Audio works indoors, needs no permission and shows no location indicator.

The app has a single audio session, which `termios say` and audio recording
share with the keep-alive. Native code that plays or records calls
`keepalive_audio_session_begin_use()` before and
`keepalive_audio_session_end_use()` after (declared in `app/KeepAlive.h`)
instead of setting the session's category or activating and deactivating it.
While the keep-alive holds audio, these helpers:

- keep `AVAudioSessionCategoryOptionMixWithOthers` in the options, so the
  user's music keeps playing, and leave out
  `AVAudioSessionCategoryOptionDuckOthers`, because ducking lasts as long as
  the session is active and the keep-alive keeps it active;
- use the playback category with the spoken-audio mode for speech, and the
  play-and-record category with output to the speaker for recording;
- never deactivate the session, and give it back to the keep-alive's own
  configuration when the last user ends.

Without the keep-alive they do what the speech and recording code did before:
speech ducks other audio, and the session is deactivated afterwards so other
apps resume.

### Continued processing (iOS 26 and later)

A `BGContinuedProcessingTask` lets work that the user started in the
foreground continue after the app leaves it. The system shows the task's
title, a subtitle and its progress in a system view with a stop button. Termios
starts one when a busy job begins while the app is in the foreground and the
mode includes `continued` (`auto,continued` for example; plain `auto` does not
start it). The subtitle shows the job's label,
and `termios busy progress PERCENT` sets the progress.

- Apple ends tasks that show little or no progress first. A job that never
  reports progress should rely on another mechanism as well.
- Closing Termios from the app switcher cancels the task without notice to the
  app.
- Developers report that the task sometimes expires early on iOS 26.
- The task identifier must begin with the app's bundle identifier and match a
  `BGTaskSchedulerPermittedIdentifiers` entry ending in `.*`. Info.plist lists
  `$(PRODUCT_BUNDLE_IDENTIFIER).continued.*`, and Termios builds each
  identifier from the bundle identifier it runs under. SideStore, which appends
  the team identifier to the bundle identifier, rewrites the matching
  Info.plist entries as well (its `ResignAppOperation.swift`). AltStore does
  not, so under AltStore the identifiers no longer match and `status` reports
  continued processing as unavailable; the other mechanisms are unaffected.
  Apple documents no wildcard that would match a bundle identifier changed
  after building.

### Background tasks

When Termios enters the background it takes a short background task to write
its status files. When jobs are busy and no mechanism is running, it takes
another one, the grace period iOS gives (about 30 seconds). When the last job
ends during that time, the grace period is given back at once and nothing is
posted; otherwise, just before it expires, a notification says how many jobs
are still busy and will pause.

### Scheduled launches

`termios keepalive schedule refresh MINUTES` and `schedule processing MINUTES
[--power]` ask iOS to launch Termios in the background now and then
(`BGAppRefreshTask` and `BGProcessingTask`). The system chooses the time from
how the phone is used and charged: the minutes are only the earliest start,
and a launch can come hours later or not at all. A processing launch with
`--power` waits for a charger. On each launch the event `refresh` or
`processing` appears in `/run/termios/events.log` and wakes
`termios keepalive wait-event` (see [Events](#events)). Background App
Refresh must be on for Termios in Settings.

Time budget of a scheduled launch:

- the guest boots first, inside the same launch. A program started from
  `/etc/inittab` may not be waiting yet when the event is posted, so it should
  wait with `--after 0` (see [Events](#events));
- Termios then keeps the launch open for 10 seconds, and after that for as
  long as a job is busy, checking every 5 seconds, until iOS ends the launch;
- iOS gives a refresh launch about 30 seconds in all, boot included, so a
  program has roughly 15 to 20 seconds for its work and must begin a busy job
  (`termios busy begin`) within 10 seconds of the event;
- a processing launch usually gets minutes, while the phone is idle (and
  charging with `--power`), but iOS can end it at any moment, which posts
  `task-expired`;
- when the mode includes audio, a busy job also tries to start the audio
  session from the background, which may extend the launch; whether iOS
  allows that in a background launch is not yet confirmed on a device.

Answering a notification question while Termios is suspended or not running
launches it in the background as well. Termios then stays up for about 10
seconds, and longer while a job is busy, within the time iOS allows, which
Apple does not document.

The identifiers are the Info.plist entries ending in `.refresh` and
`.processing`, registered by their exact text, so they keep working when an
installer changes the bundle identifier.

The handlers are registered at every launch, also in recovery mode, because
iOS terminates an app it launches for a task it has no handler for. In
recovery mode, in safe mode, or when the guest failed to start, such a launch
is completed at once and every scheduled request is cancelled.

### Picture in Picture

`AVPictureInPictureController` can show a sample-buffer layer, for example a
small live view of the terminal, while the app is in the background. It needs
the same `audio` background mode and an active playback session, so on its
own it keeps the app alive no longer than the silent audio session does.
Apple documents that it must start from a user action (or automatically
when the app leaves the foreground, for content meant to be the user's
focus), and the window stays on screen over other apps until closed. Termios
does not offer it: it adds a visible window and new failure cases on top of
the audio mechanism and adds no run time.

## Modes and policy

| Command | Effect |
|---|---|
| `termios keepalive on [MODE]` | Hold the app with MODE (default: the saved mode, initially `auto`). |
| `termios keepalive on [MODE] --for MINUTES` | The same, turning off by itself after MINUTES. |
| `termios keepalive off` | Stop holding the app; busy jobs still hold it. |
| `termios keepalive mode MODE` | Choose the mechanisms and turn on. |
| `termios keepalive mode MODE --while-busy` | Choose the mechanisms, holding only while a job is busy. |
| `termios keepalive mode off` | Hold nothing, not even for busy jobs. |

MODE is `auto`, `location`, `audio`, `continued`, `both` (location and audio)
or a comma-separated list such as `location,audio` or `auto,continued`.
`auto` uses audio and adds location when permission was already given (it
never asks). Continued processing, which shows a system progress view, is
used only when the mode names it.

The keep-alive releases everything:

- at or below 20 percent battery (the level iOS reports, rounded to a whole
  percent) while not charging, until the battery is charging or 5 points
  higher (`set low-battery PERCENT`, 0 never);
- at thermal state `serious` or above, until it is two states lower: from
  `serious` back to `nominal`, from `critical` back to `fair` (`set thermal
  serious|critical|never`), so a phone hovering between two states does not
  start and stop the mechanisms each time.

`on` is forgotten when the app is terminated, unless `set persist on` was
given; the mode and the other settings are kept. `set persist on` needs the
`keepalive` permission at `always` (Settings > Permissions > Background
keep-alive): a permission given only for the session cannot make keep-alive
come back at every launch, and the command then exits with status 5.
`set persist off` needs only the usual permission.

Termios itself can turn every mechanism off, for example in a safe mode: then
`on` fails with a message, busy jobs hold nothing, location data for programs
is withdrawn (from open readers too), scheduled background launches are
cancelled, and the grace-period notice no longer suggests
`termios keepalive on`.

### Failed launches

If three launches in a row stop before they finish (a crash or a hang while
starting), the next launch opens Termios in its recovery mode, and
`termios keepalive on` does not come back by itself even with `persist on`.
The counter lives in the app's private storage. A record of the previous run
that cannot be used (wrong types, too large, not a regular file) is set
aside as `journal.json.bad-SECONDS` in that storage, and `last-exit.json`
then has a `problem` field saying what was wrong.

On the first launch Termios unpacks the Linux system that comes with the app.
When that fails (for example when the device is out of space), or when the
folder that holds the Linux file systems cannot be read, Termios opens on a
screen that says what failed, with **Try Again**, instead of a terminal that
could not boot. Try Again removes what the failed attempt left, so no half
unpacked file system stays behind, and unpacks the system again. Linux starts
when the app opens, so after a successful retry the screen asks to close
Termios (its **Close Termios** button) and open it again.

`termios keepalive doctor` explains in plain words whether Termios is
protected right now and why: the mode, permissions, battery and thermal
releases, the audio session, continued processing, notification permission
and the last suspension, each with what to change. It exits 0 when protected
and 1 when not.

## Busy jobs

```sh
termios busy run -- make test          # notify with exit status and duration when done
termios busy run --label deploy --no-notify -- ./deploy.sh
id=$(termios busy begin "long sync"); ...; termios busy end "$id" --status $? --notify
termios busy progress 40               # lock-screen notification and continued processing
termios busy list
```

A busy job tells the keep-alive that work is in progress. With keep-alive off
and a mode chosen (the initial state), the app is held while any job is busy
and released when the last one ends. A job ends when `end` is called, or when
the process that began it exits: `run` uses its own shell, and `begin` the
shell it was called from. A job that is never ended stops holding the app
after 12 hours (`job begin --max-hours HOURS`, or `termios keepalive set
job-max-hours HOURS` for the default; 0 never), which posts the `busy-expired`
event. `termios notify --ask --wait` counts as a busy job while it waits, for
the wait's length or at most 12 hours. Completion notifications appear only once notifications are
allowed; the first `termios notify` asks for that permission, `termios busy`
never does.

With `termios keepalive set progress-notifications on` (off by default),
`termios busy progress PERCENT` also updates one quiet notification per job
(no sound, passive level, so the screen stays dark), at most every 10 seconds
except at 100 percent; the completion notification replaces it. This is the
lock-screen progress available without a Live Activity, which needs an app
extension.

`termios wake-lock` and `termios wake-unlock` behave like the Termux commands
of the same names: they run `termios keepalive on` and `off`.

## When the phone is locked

- Guest files stay readable and writable after the phone locks, provided it
  was unlocked once since starting: Termios uses the system's default data
  protection, which allows that. Right after a restart, before the first
  unlock, the app cannot read its files and does not run guest programs.
- Network connections continue while the app is held. While it is suspended,
  servers close idle connections; a program sees them fail after the
  suspension.
- Timers in the guest are late by the length of a suspension: `sleep 60`
  started before a ten-minute suspension ends at once afterwards.
- A Focus mode can hold back notifications. A free developer account cannot
  use time-sensitive notifications, so questions arrive with the normal
  (active) level, or passive with `--level passive`.
- Closing Termios from the app switcher terminates it and every guest process,
  whatever keeps it alive.

## Knowing that work was paused

A heartbeat runs every 2 seconds and compares a clock that keeps counting
while the app is frozen with the time of its previous tick. A tick more than
3 seconds late means the app was suspended for that long. When nearly all of
that time the phone itself was asleep, the gap is reported as device sleep
(`(device asleep)` in the log, a `wake` event) and not counted as a
suspension. The heartbeat costs nothing while iOS has suspended the app,
since it does not run then:

```sh
termios keepalive gaps                 # suspensions since launch
cat /run/termios/gaps.log              # every suspension, with what held the app at the time
```

Each suspension also becomes a `resume` event (see [Events](#events)), so a
long-running program can react, for example by reconnecting.

When Termios was terminated, the next launch writes what is known about it to
`/run/termios/last-exit.json` (also `termios keepalive last-exit`): when the
previous run was last seen, whether it was in the foreground or the
background, which mechanisms held it, whether it had memory warnings, which
busy jobs were lost, and a likely reason. iOS does not tell an app why it was
terminated; the reason is inferred from a marker written at each change of
state and cleared at a clean exit. MetricKit reports, which the system
delivers about once a day with counts of terminations by cause (memory limit,
watchdog, background task timeout and others), are saved under
the app's private storage; the latest ones are in
`/run/termios/metrickit.json` and the latest counts in
`/run/termios/exit-counts.json`.

## Events

`/run/termios/events.log` and `termios keepalive wait-event` are a stable
interface for guest programs such as a job runner. Format version 1, one line
per event:

```text
VERSION TIME LAUNCH SEQUENCE EVENT [DETAIL]
1 2026-12-01T04:12:09Z 1796098329 7 refresh
1 2026-12-01T04:20:31Z 1796098329 9 notify-answer ask-1a2b3c4d option
```

- `VERSION` is `1`. A change to the meaning of a field gets a new version;
  new events and new detail text do not.
- `TIME` is UTC in ISO 8601.
- `LAUNCH` identifies the run of the app: its start, in seconds since the
  epoch. It changes after every launch.
- `SEQUENCE` counts from 1 within a launch, with no gaps.
- `EVENT` is one word of lowercase letters and hyphens. `DETAIL` is the rest
  of the line, with newlines replaced by spaces; it is for people and logs,
  and its wording may change, except where the table says otherwise.

| Event | When | Detail |
|---|---|---|
| `launch` | The app started; the first event of each launch. | |
| `previous-run` | The previous run did not end cleanly. | The reason, as in `last-exit.json`. |
| `foreground` | The app came on screen. | `launch` when it started on screen. |
| `background` | The app left the screen. | |
| `resume` | A suspension ended. | Seconds frozen and asleep. |
| `wake` | The phone woke after sleeping, with the app otherwise running. | Seconds asleep. |
| `journal-reset` | The previous run's record could not be used and was set aside. | What was wrong. |
| `refresh`, `processing` | A scheduled background launch started. | |
| `task-expired` | iOS ended a scheduled launch. | `refresh` or `processing`. |
| `notify-answer` | A question was answered. | The question id, then `option`, `reply`, `dismiss` or `open` (stable). |
| `memory` | Memory pressure. | `warning` or `critical` (stable). |
| `busy-begin`, `busy-end`, `busy-expired` | A busy job began, ended, or reached its maximum age. | The job id first (stable), then its label or result. |
| `keepalive`, `keepalive-expired` | What holds the app changed; `on --for` ran out. | |
| `keepalive-disabled`, `keepalive-enabled` | Termios turned every mechanism off (safe mode), or allowed them again. | |
| `audio-interrupted`, `audio-resumed` | A call, alarm or Siri took the audio session, and it came back. | |
| `continued-start`, `continued-expired`, `continued-refused` | Continued processing started, ended early, or was refused. | |
| `suspending` | The grace period for busy jobs ran out. | |
| `schedule-refused`, `metrickit` | A schedule request failed; MetricKit delivered a report. | |
| `inbox-hook` | The [Inbox hook](FILES.md#the-inbox-hook) ended, did not start, or was refused because 16 runs were waiting. | The hook's name and the arrived path first, then how it ended and the start of its output. |

`termios keepalive wait-event` blocks until an event arrives and prints it as
a line of the format above, or as JSON with `--json` (keys `version`, `time`,
`launch`, `seq`, `event`, `detail`). Without `--after` it waits for an event
after the moment it starts. With `--after SEQUENCE` it returns the first event
with a higher sequence number in the current launch, at once if there is one,
so a loop that passes the last sequence it handled misses nothing;
`--after 0` returns the launch's first event still held, from the last 256.
A program that starts after the event it cares about (for example a daemon
started late in a background launch) uses `--after 0` and skips what it does
not need. The sequence restarts with each launch, so a saved sequence is only
meaningful together with its `LAUNCH` value. `--timeout SECONDS` exits 4 when
nothing arrives.

```sh
seq=0
while line=$(termios keepalive wait-event --after "$seq" --timeout 3600); do
    set -- $line
    seq=$4
    case $5 in
        refresh|processing) termios busy run --no-notify -- run-queued-jobs ;;
        notify-answer) handle-answer "$6" ;;
    esac
done
```

## Notifications that ask

```sh
answer=$(termios notify --ask "Merge the branch?" --option yes --option no --wait 900) &&
  [ "$answer" = yes ] && git merge feature
termios notify --ask "Commit message?" --reply --wait 0
id=$(termios notify --ask "Approve the release?" --option approve --option reject)
termios notify --collect "$id" --wait 3600
termios notify --id build --progress 3/10 "Building"
```

The buttons and the text field work from the lock screen. Answering needs the
phone unlocked (Face ID or the passcode) unless `--no-auth` is given. The
answer reaches Termios in one of two ways:

- while Termios runs (kept alive, or in the foreground), the waiting command
  prints the answer at once;
- when Termios was suspended or terminated, iOS launches it in the background
  to deliver the answer. A waiting command that was suspended continues and
  prints it; one that was terminated is gone, and the answer is kept for
  `termios notify --collect ID` for seven days.

Questions and answers are kept in the app's private storage; programs reach
them only through `termios notify`. Each question carries a random value that
its notification and its answer must match, so asking again with the same
`--id` makes the earlier question stale: a command still waiting for it exits
1 with a message instead of competing for the new answer.

`--wait` exits 0 with the chosen button's label or the typed text, 1 when the
notification was cleared or opened without an answer, and 4 when the time ran
out (the question is then removed). Without `--wait` the command prints the
question's id.

## Memory

iOS terminates an app that uses more memory than its limit, which depends on
the device and is lower in the background. Termios publishes its budget:

```sh
termios keepalive memory               # footprint, what is left, the limit
cat /run/termios/memory.json           # the same, measured when the file is opened
termios keepalive memory watch "$$" USR1   # signal this process on memory pressure
```

On a memory warning the app adds a line to `memory.log`, records an event,
and sends the chosen signal (default `SIGUSR1`) to each watching process, for
example to make a build reduce its parallel jobs. A program can register
itself, its parent shell, or their descendants, not other processes and not
pid 1; `SIGKILL` and `SIGSTOP` are refused. A watcher is forgotten when its
process exits, and a later process with the same pid under another parent is
not signalled.

## Starting work from Shortcuts

A Shortcuts personal automation (time of day, charger connected, arriving
somewhere, a Focus turning on) can open Termios with the **Open App** action or
by opening a `termios://` URL. The launch, or the return to the foreground,
appears as a `foreground` event, so a program waiting in
`termios keepalive wait-event` (started from `/etc/inittab` or a terminal)
can start the work and hold the app with `termios busy`. Automations that
run without asking first are set in the Shortcuts app; iOS asks before some
triggers run.

No URL starts a guest command directly; that would let any app or web page
run commands in Termios.

## Files

| File under `/run/termios` | Contents |
|---|---|
| `keepalive.json` | The keep-alive status, as `termios keepalive status --json`. |
| `events.log` | The latest 1000 events, including earlier runs, one per line. |
| `gaps.log` | The latest 1000 suspensions and device sleeps. |
| `last-exit.json` | How the previous run ended. |
| `journal.json` | The current run's state, updated every minute. |
| `memory.json`, `memory.log` | Memory budget (measured at open) and warnings. |
| `metrickit.json`, `exit-counts.json` | The latest MetricKit payloads (a JSON array) and termination counts. |
| `launch-id` | One line that changes at each app launch (the launch time and the app's process ID). |

Each of these is a read-only device node: opening it takes a snapshot of the
app's own records, and reading returns that snapshot. They are not regular
files (size 0 in `ls -l`, no modification time to watch, `tail -f` does not
follow them); poll by reading again, or use `termios keepalive wait-event`.
Writing to them fails. Deleting or replacing them changes only the guest's own
view: the app keeps its records in private storage that guest programs cannot
reach, never reads anything back from `/run/termios`, and recreates the nodes
at the next launch. Installing OpenRC, which mounts a fresh `/run`, hides
them until then.

## Battery

The figures below are expectations, not measurements; the
[test plan](#checks-on-a-device) measures them per mode.

- Location at three kilometres: low, mostly cell and Wi-Fi positioning, with
  the radio waking for each update.
- Audio: the audio hardware stays on and the engine renders a buffer ten
  times a second; low, comparable to playing music quietly.
- Continued processing: no cost beyond the work itself.
- The work itself dominates: the guest runs on an interpreter, so a build
  that keeps a core busy drains the battery as fast in the background as in
  the foreground. The low-battery and thermal limits are on for this reason.

## Checks on a device

These behaviours depend on iOS and can only be confirmed on a phone:

1. For each of `location`, `audio` and `auto`: start
   `while sleep 10; do date; done > /tmp/tick.log &`, lock the phone for 5, 30
   and 120 minutes, then compare `tick.log` with `termios keepalive gaps`. With
   keep-alive off, the same loop shows the suspension.
2. Battery use per hour for each mode with the phone locked and idle, from the
   battery level before and after.
3. A phone call and an alarm during `audio` mode: `status` shows the
   interruption and the restart, and `gaps.log` shows any suspension.
4. `termios notify --ask` answered from the lock screen, with Termios alive,
   then after closing it from the app switcher followed by
   `termios notify --collect`.
5. `termios busy run -- sleep 120` started in the foreground on iOS 26: the
   system progress view appears and ends with the job.
6. A scheduled refresh launch, and `last-exit.json` after the app is closed
   from the app switcher and after a memory termination.
