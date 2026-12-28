# Shortcuts

Termios and the Shortcuts app work in both directions:

- a Linux program runs one of the user's shortcuts with `termios shortcut`
  and receives its text result;
- a shortcut, and so an automation (time of day, an NFC tag, a Focus change,
  the Action button, Siri), runs a Linux command with the actions Termios
  adds to Shortcuts and receives its output, or queues a job that runs later,
  for as long as it needs.

## From Linux to Shortcuts

```sh
termios shortcut [-i TEXT | -f FILE | -p] [-w SECONDS] [--] NAME
```

Runs the shortcut `NAME`, passing text, a file's contents, or the clipboard as
its input, and prints the text the shortcut outputs. Shortcuts comes to the
front while the shortcut runs and returns to Termios when it ends, so
Termios has to be in the foreground when the command starts (status 3
otherwise). The options, limits, and exit statuses are in
[Links, sharing and other apps](guest-commands/links.md#termios-shortcut).
Each run asks for the `shortcut` permission, per shortcut name
([permission policy](GUEST_POLICY.md)).

## From Shortcuts to Linux

Termios adds four actions to the Shortcuts app, under Termios and in the
Linux category. They need iOS 16 or later.

| Action | What it does | Parameters | Result |
|---|---|---|---|
| Run Command | Runs a command line or a shell script with `/bin/sh -c`, without opening Termios. | Command; Working Directory, Input, Input File, Timeout, Keep Running After Timeout | Command Result |
| Run Script File | Runs a file in the guest, such as `/root/bin/backup.sh`, without opening Termios. An executable file runs by itself, so its `#!` line counts; any other file runs with `/bin/sh`. | Script, Arguments; the same options as Run Command | Command Result |
| Open Terminal with Command | Brings Termios to the front and runs the command in a new terminal session, which stays open when the command ends. | Command; Working Directory | none |
| Queue Job | Queues a job for the guest's job daemon, `termios jobd`, without opening Termios and without waiting for it. The job runs a template defined in Linux; the action carries no command. See [Queue Job](#queue-job). | Template; Input, Idempotency Key, Notify | Queued Job |

Command Result is the command's standard output when it is passed on as text,
for example to Show Result or Text. Get Details of Command Result gives its
properties:

| Property | Value |
|---|---|
| Standard Output | Text the command wrote to standard output. |
| Exit Status | The exit status; 128 + N when signal N ended the command; -1 when it was left running after the timeout, or in the rare case that the status could not be read. |
| Standard Error | Text the command wrote to standard error. |
| Timed Out | Whether the timeout was reached (with Keep Running After Timeout). |
| Output Truncated | Whether output beyond 1 MiB was dropped. |

A command that exits with a status other than 0 is not an error for
Shortcuts: the shortcut goes on, and If Exit Status can decide what follows.
The action fails, and the shortcut stops with the message, when the command
cannot start, when it is stopped at the timeout, or when running commands is
not allowed. After a timeout the message ends with the last 2,000 characters
the command wrote to standard output and to standard error.

The command has ended when its process has ended, whichever of its threads
ends last, so threaded programs such as those written in Go are reported as
soon as they exit.

### Turning it on

A shortcut or an automation can run while nobody watches the phone, so the
actions are refused until the user allows them. In Termios, choose Settings >
Permissions > Allow Shortcuts to run commands > Always, and for Queue Job,
Allow Shortcuts to queue jobs > Always; each permission allows only its own
actions. Turning one on needs a confirmation and Face ID, Touch ID, or the
passcode, like every permission that allows more. While a permission is off,
its actions fail with a message that says so, and while safe mode is on, every
action does. Turning a permission Off again takes effect at once.

Run Command, Run Script File, and Queue Job also need the phone unlocked. Siri
and some automations can start a shortcut on a locked phone; such a run fails
with a message that asks to unlock the phone and run the shortcut again. To let
these actions run on a locked phone too, for example from an automation at
night, turn on Settings > Permissions > Allow Shortcuts to run commands while
the phone is locked, which is off until turned on and needs the same
authentication. Termios tells a locked phone by the app's protected data being
unavailable, which happens a few seconds after the phone locks; a run in those
first seconds is not refused. Open Terminal with Command brings Termios to the
front, which always needs the phone unlocked.

Once the permission is on, every shortcut that contains one of its actions runs
its command without asking again, including a shortcut imported from a link and
an automation set to Run Immediately. The Shortcuts app's own question about
sharing items with Termios does not cover the command text. Read a shortcut
from somewhere else before running it.

Never put Shortcut Input, Ask for Input, Dictate Text, or anything another app
or a web page can supply into the Command of Run Command or Open Terminal
with Command, or into the Script or Arguments of Run Script File. Any app and
any web page can start a shortcut by name with input of its choosing
(`shortcuts://run-shortcut?name=NAME&input=text&text=TEXT`), and whoever
holds the phone can speak to Siri; text put into the command becomes a
command that runs as the user the terminal logs in as. Pass such text as
Input or Input File instead, where the command reads it as data, as the
[share sheet example](#a-file-from-the-share-sheet) does.

### How a command runs

- It runs with the guest's `/bin/sh` as the user the terminal logs in as
  (`root` unless the launch command logs in as another user), in a new
  session and process group, in Working Directory or else that user's home
  directory. Use `bash -c '...'` inside the command for bash.
- The command text and the arguments are data for the guest shell. No shell
  of iOS sees them, and they never become part of a path outside the guest.
- The environment is `PATH`, `HOME`, `USER`, `LOGNAME`, `SHELL=/bin/sh`,
  `LANG=C.UTF-8`, `TERM=dumb`, `TZ` with the phone's time zone, and
  `TERMIOS_SHORTCUT_ACTION` set to `run-command` or `run-script`. Profile
  files are not read; set what else the command needs in the command itself.
- Standard input is Input (text) or Input File (a file's bytes, up to
  16 MiB), and empty when neither is given; giving both is an error. A larger
  file is refused by its size, before it is read.
- Standard output and standard error are kept up to 1 MiB each; the rest is
  read and dropped, so the command never waits on a full pipe. Bytes that are
  not valid UTF-8 come back as U+FFFD.
- The command is 64 KiB at most; for longer scripts, use Run Script File.
- The command has the same rights as one typed in the terminal and no more:
  the guest commands it calls (`termios notify`, `termios clipboard`, and the
  others) ask the [permission policy](GUEST_POLICY.md) as usual. Nothing that
  asks with a prompt can be granted while Termios is in the background; such
  requests exit with status 3.

### In the background and in the foreground

Run Command and Run Script File do not open Termios. When Termios is not
running, iOS starts it in the background for the action, and Linux boots as
it does at every launch.

An action that runs in the background gets 30 seconds from iOS, which ends the
whole app, with every terminal session in it, when one takes longer. For this
reason the Timeout parameter is 15 seconds by default and at most. The timeout
counts from the moment the action starts, so the time Linux takes to boot, or
a busy Termios takes to start the command, is part of it.

At the timeout the command is stopped with SIGKILL, together with every
process in its process group, and the action fails with a message that
suggests Open Terminal with Command. Stopping the command and collecting its
output take at most a few more seconds: every run ends within 20 seconds of
its start. A program that moved itself into another session or process group,
such as a daemon, is not stopped.

Stopping the shortcut while the action runs stops the command the same way,
unless Keep Running After Timeout is on.

With Keep Running After Timeout on, the command is left running at the
timeout instead, and the action returns what it wrote so far with Timed Out
set and Exit Status -1. Termios stops reading its output then: a later write
to standard output or standard error fails with EPIPE, or ends a program
that does not ignore SIGPIPE, so a command meant to go on should send its
output to a file, as in `long-job > /root/job.log 2>&1`. iOS suspends Termios
soon afterwards, and the command then pauses until Termios runs again.

Open Terminal with Command brings Termios to the front, so it needs the phone
unlocked, and the command can read the keyboard and run for as long as it
needs. Use it for anything interactive or longer than 15 seconds.

`termios shortcut`, the other direction, needs Termios in the foreground.

### Queue Job

Queue Job writes a job file into the spool of `termios jobd`
([Job spool](JOB_SPOOL.md)) and returns at once. The job runs while Linux
runs, even long after the shortcut has ended, with no 15-second limit, so
Queue Job is the way for an automation to start long work, such as a test run
or a sync.

The job can only name a template that the guest user created with
`termios job template add NAME [OPTIONS] -- PROGRAM [ARG...]`, which fixes the
program, its directory, timeout, and the other settings
([App-side contract](JOB_SPOOL.md#app-side-contract)). The command never comes
from the shortcut, so text from another app or a web page can only arrive as
Input, which the job reads as data: from the file named by
`TERMIOS_JOB_INPUT`, and on its standard input unless the template sets one.
A template that does not exist is refused by the daemon when it picks the job
up, and the job ends as `rejected`.

| Parameter | Meaning |
|---|---|
| Template | The template's name: up to 40 letters, digits, `-`, and `_`. |
| Input | Text for the job, up to 60 KiB. |
| Idempotency Key | Optional. A job with the same key as one queued in the last 24 hours is recorded as a duplicate and not run, so an automation that fires twice runs the work once. Derive the key from the trigger and the date, such as `charger-tests-2026-11-30`. |
| Notify | Never (default), On Failure, or Always: when the job ends, `termios jobd` posts a notification with `termios notify`. |

The result, Queued Job, is the job's ID when passed on as text, such as
`app-20261130T210405Z-3f2a9c1d`; its properties are Job ID, Waiting for
termios jobd, and Message. When no daemon runs, the job waits in the spool
and Waiting for termios jobd is on; the job runs once `termios jobd` starts, for
example when Linux next starts after `termios service enable jobd`
([Starting the daemon](JOB_SPOOL.md#starting-the-daemon)). In Linux,
`termios job status ID` and `termios job logs ID` show the job.

When Termios is not running, iOS starts it in the background for the action
and Linux boots; the action waits up to 15 seconds for that, then writes the
job. Whether the job then runs before iOS suspends Termios again depends on
how long iOS lets Termios run; it runs at the latest when Termios next runs.

### The log

Each run is recorded in two places, without the command and without its output.
Settings > Permissions > Activity shows it as a request for `shortcuts.run`
with the action's name. The session journal's `events.log`
(`/run/termios/events.log` in the guest) has it as a `shortcuts` event whose
detail names the action, the exit status, and the duration, such as
`run-script exit 0 after 3.4 s` or `run-command timeout, stopped after 15.1 s`.

Queue Job is recorded as a request for `shortcuts.jobs` and as a `shortcuts`
event such as `queue-job app-20261130T210405Z-3f2a9c1d, daemon running`; the
daemon's own audit log (`~/.termios/spool/logs/audit.log`) records the job
with its origin, `intent:Queue Job`.

## Examples

### A script at a time of day

This script refreshes a repository every morning and reports what changed:

```sh
#!/bin/sh
# /root/bin/morning.sh
cd /root/notes || exit 1
git pull --ff-only -q && git log --oneline --since=yesterday
```

Run `chmod +x /root/bin/morning.sh`, then in Shortcuts choose Automation > New
Automation > Time of Day, 07:00, Daily, Run Immediately, and add the actions:

1. Run Script File, Script `/root/bin/morning.sh`, Timeout 15.
2. If Exit Status of Command Result is 0: Show Notification with Command
   Result; Otherwise: Show Notification with Standard Error of Command Result.

A pull that takes longer than 15 seconds is stopped; for a large repository,
use Open Terminal with Command `/root/bin/morning.sh` in an automation that
runs when the phone is in use.

### A file from the share sheet

This shortcut appears in the share sheet for files and counts the lines of
the shared file in Linux. The file goes to the shared folder, and its name
goes to the command as input, so the name never becomes part of the command
text:

1. Shortcut details: Show in Share Sheet, receiving Files.
2. Save File: Shortcut Input, to On My iPhone > Termios > `incoming`, Ask
   Where to Save off, Overwrite If File Exists on.
3. Run Command, Command:

   ```sh
   IFS= read -r name
   wc -l < "/mnt/Termios/incoming/$name"
   ```

   Input: Name of Shortcut Input.
4. Show Result: Command Result.

The file stays in `/mnt/Termios/incoming`, where Linux programs and the Files
app both see it.

### A Linux script that uses a shortcut's result

A shortcut called "Today's Events" with the actions Find Calendar Events
(Start Date is today) and Stop and Output (the events' titles) gives a guest
script the day's calendar, which Linux programs cannot read themselves:

```sh
#!/bin/sh
events=$(termios shortcut -w 30 "Today's Events") || {
    echo "no events: termios shortcut exited $?" >&2
    exit 1
}
printf '%s\n' "$events" > /root/notes/today.txt
```

Termios has to be in the foreground when the script runs the shortcut.

## Testing without the Shortcuts app

The actions are App Intents (iOS's way for an app to offer actions to
Shortcuts and Siri) declared in `app/ShortcutsIntents.swift`; that
file only declares them and calls `TermiosShortcutRunner` in
`app/ShortcutsRun.m`. The worker's checks, argument and environment
construction, exit statuses, text decoding, and output limits are in
`app/ShortcutsRunPure.m`. The "Guest command tests" workflow
(`tests/guest-commands/unit.m`) tests them on a Mac without the simulator, as
well as Queue Job's checks, job ID, and job file. The defaults of
`shortcuts.run` and `shortcuts.jobs` are tested with the permission core in
`tests/policy`.

The simulator self-test (`tests/sim/selftest.sh`) has the app queue jobs the
way Queue Job does, through the self-test mode in `app/SelfTest.m`. It checks
that a job for a template defined in the guest runs, that one for an
undefined template is refused, and that the request is refused while Allow
Shortcuts to queue jobs is off.
