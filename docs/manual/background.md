# Keeping work alive

Part of the [Termios manual](README.md). [Background work](../BACKGROUND.md)
is the reference for this chapter, including the event log format and the
battery reasoning.

## What iOS does

iOS suspends an app a few seconds after it leaves the screen or the phone
locks. While Termios is suspended, every Linux program stops: a build pauses,
a download stalls, and servers stop answering. When Termios is opened again
the programs continue, unless iOS ended the app in the meantime, for example
to free memory; then the programs are gone. Closing Termios from the app
switcher always ends every program.

## Programs in a session

While a program runs in a session (an editor, a build, or a coding agent),
Termios keeps itself awake after you leave it or lock the phone, by playing
silence mixed with other apps' audio. When the last such program ends, iOS can
suspend Termios again. A shell that waits at its prompt does not keep
Termios awake. Like the keep-alive below, this protection stops at 20 percent
battery or less while not charging and when the phone gets hot, and a phone
call can interrupt it. Settings > Terminal > **Keep Programs Running** turns
the protection off, as does `termios keepalive mode off`.

## Keep-alive

Termios can keep itself running in the background with mechanisms that iOS
offers for other purposes:

| Mode | How | Visible sign | Costs and limits |
|---|---|---|---|
| `audio` | Plays silence, mixed with other apps' audio | None | Stops during calls, alarms, and Siri, and restarts afterwards. |
| `location` | Coarse location updates | The location arrow in the status bar | Needs location permission; uses some battery. |
| `continued` | A continued-processing task for a busy job, iOS 26 and later | A system progress view with a stop button | Starts only in the foreground; iOS may end it. Not available under AltStore. |
| `auto` | Audio, plus location when permission was already given, plus continued processing for busy jobs | | The default. |

```sh
termios keepalive on              # keep running in the background (mode auto)
termios keepalive on --for 60     # the same, for an hour
termios keepalive on location     # with a particular mode
termios keepalive off
termios keepalive status          # what holds the app now
termios keepalive doctor          # is Termios protected, and what to change if not
```

`doctor` answers in plain words, such as "Protected: no. iOS suspends
Termios a few seconds after it leaves the screen", followed by what to
change, and exits 0 when protected and 1 when not.

The keep-alive lets go by itself at 20 percent battery or less while not
charging, and when the phone gets hot (thermal state serious), to protect the
battery and the phone; `termios keepalive set low-battery 10` and
`termios keepalive set thermal critical` change the limits. The `on` setting
is forgotten when the app ends unless `termios keepalive set persist on` was
given, which needs Settings > Permissions > Background keep-alive at **Always**.
`termios wake-lock` and `termios wake-unlock` are other names for `on` and
`off`.

## Busy jobs

Instead of keeping Termios awake all the time, mark the work that needs it:

```sh
termios busy run -- make -j2                 # held while make runs; a notification when it ends
termios busy run --label deploy -- ./deploy.sh
id=$(termios busy begin "sync photos"); rsync ...; termios busy end "$id" --status $? --notify
termios busy progress 40                     # progress on the lock screen
termios busy list
```

With keep-alive off, which is the initial state, Termios still holds itself
awake while any busy job runs and lets go when the last one ends. A job ends
with `end`, or when the shell that began it exits. `termios keepalive mode
off` turns off the hold for busy jobs as well. The notification at the end of
a job appears only if notifications were allowed; `termios notify` asks for
that permission the first time it runs.

If a busy job is running and nothing can hold the app, iOS gives about 30
seconds; just before they run out, a notification says how many jobs will
pause.

## Kept programs

When iOS ends Termios, every Linux program ends with it. `termios keep`
keeps a long-lived terminal program, such as a coding agent, an editor, or a
REPL (an interactive language prompt), between visits, and starts it again
where it left off after the app was stopped ([Kept programs](../KEEP.md)).
Each kept program has its own session of tmux, a program that keeps terminals
open while nobody watches them; install it with `apk add tmux`.

```sh
termios keep agent --resume 'my-agent --continue' -- my-agent   # start, or come back
termios keep agent                                                # come back later
termios keep list                                                 # what is kept
```

**Ctrl-B then D** detaches: the program keeps running and the shell returns.
After the app was stopped, the first shell of the next launch prints a line
such as `kept: agent was stopped (/root/project). Resume with: termios keep
agent`, and `termios keep agent` starts the `--resume` command (or the
original one) in the recorded directory and attaches the terminal to it. What
the program had saved to disk comes back this way; its memory, screen, and
child processes do not.

`termios keep auto on` resumes the program by itself when exactly one was
stopped. With `--snapshot`, a [snapshot](../SNAPSHOTS.md) of the directory is
taken before the first start, and `termios keep warm NAME on` starts the
program whenever Linux starts, at the cost of its memory for as long as the
app runs. SSH logins can attach to the same program
([Log in from another computer](../INBOUND_ACCESS.md)).

## Jobs and services

`termios job` queues commands for `termios jobd`, a daemon (a program that
runs in the background) that runs them whenever Linux runs, with time limits,
retries, schedules, and a log for each job. `termios service` keeps such a
daemon, or any other long-running program, going
([Job spool](../JOB_SPOOL.md)). The tools are installed with
the app; `termios job` and `termios jobd` need `apk add python3`.

```sh
termios service add jobd -- /usr/local/bin/termios-jobd
termios service start jobd                      # now
termios service enable jobd                     # also whenever Linux starts
termios job add --notify always -- make test    # prints the job's ID
termios job schedule add nightly --every 1d -- git -C /root/src pull --ff-only
termios job list
termios job logs ID
```

Nothing starts by itself. `termios service enable NAME` adds a line to
`/etc/inittab`, so the service starts when Linux starts, also at the
launches iOS makes in the background for an automation or a refresh. A
login shell starts the service too. `termios service disable` for the last
enabled service removes the line.

Jobs run only while Termios runs: a suspension pauses them without counting
against their time limits, and a job cut off by the app ending runs again when
the daemon next starts (by default at most three times).
[Server services](../JOB_SPOOL.md#server-services) has ready-made definitions for Redis, nginx, and PostgreSQL.

## Knowing what happened

```sh
termios keepalive gaps            # how often and how long Termios was suspended
termios keepalive last-exit       # how the previous run ended, as far as known
termios keepalive memory          # memory used and left before iOS ends the app
```

The same information is in files under `/run/termios`, and
`termios keepalive wait-event` lets a program wait for events such as a
return to the foreground, a suspension ending, or a question being answered.

### Status files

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

Each file is a read-only snapshot taken when it is opened. Writing fails, and
`tail -f` does not follow the files; use `termios keepalive wait-event`
instead. Questions and their answers are reachable only through
`termios notify`.

## Notifications and questions

```sh
make && termios notify -t build "finished"           # a notification
termios notify --id build --progress 3/10 "Building"   # one that is updated in place
answer=$(termios notify --ask "Deploy to production?" --option yes --option no --wait 900)
termios notify --ask "Commit message?" --reply --wait 0
```

The first `termios notify` asks for permission to show notifications. Every
notification from a Linux program carries the subtitle "From a Linux
program".

A question (`--ask`) has up to four buttons (`--option`) or a text field
(`--reply`), answered from the lock screen or the notification banner.
Answering needs the phone unlocked unless `--no-auth` is given. With
`--wait SECONDS` the command waits and prints the chosen button or the typed
text; `--wait 0` waits without a limit. The command exits 1 when the
notification was cleared or opened without an answer, and 4 when the time ran
out.

If Termios was suspended, iOS starts it in the background to deliver the
answer, and the waiting command continues. When Termios had been closed, the
waiting command is gone; ask without `--wait` to get an id, and read the
answer later, for up to seven days:

```sh
id=$(termios notify --ask "Approve the release?" --option approve --option reject)
termios notify --collect "$id" --wait 3600
```

A Focus mode can hold notifications back. Time-sensitive notifications are
not available to a sideloaded app with a free account.

## Downloads that continue while suspended

```sh
termios download -o alpine.tar.gz https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/alpine-minirootfs-3.24.2-aarch64.tar.gz
```

`termios download` hands the transfer to iOS, which continues it while
Termios is suspended or closed. If no command is waiting when it finishes, a
notification says so, and `termios download --list` and
`termios download --collect ID FILE` fetch the result within seven days.

## Scheduled launches and Shortcuts

`termios keepalive schedule refresh MINUTES` asks iOS to start Termios in the
background now and then, for about 30 seconds. iOS chooses the time, which
can be hours later or never; Background App Refresh must be on for Termios.
A Shortcuts personal automation can open Termios at a time or place; a
program waiting in `termios keepalive wait-event` then sees a `foreground`
event and can start work. No link can run a Linux command directly. Nothing
starts Termios when the phone starts.

An automation can also queue work without opening Termios, with the Queue
Job action. The job names a template (a command prepared in advance) defined
in Linux (`termios job template add`) and runs under `termios jobd`, the
[job spool](../JOB_SPOOL.md) daemon, for as long as it needs while Termios
runs. For this, "Allow Shortcuts to queue jobs" has to be on in Settings >
Permissions; it is off until turned on. Nothing starts the daemon by itself:
`termios service enable jobd` makes it start whenever Linux starts, including
the launches iOS makes in the background for an automation
([Jobs and services](#jobs-and-services)). Otherwise a queued job waits until
the daemon is started. With Notify on the action, the end of
the job posts a notification.
