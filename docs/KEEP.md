# Kept programs

`termios keep` keeps a long-lived terminal program, such as a coding agent,
an editor, or a REPL (the interactive prompt of a language), running between
visits, and starts it again where it left off after the app was stopped.

Two costs go away:

- **Start-up.** A large program can take many seconds to become ready in the
  guest, because its start-up code runs in the interpreter. A kept program
  pays that once; coming back to it attaches in a fraction of a second.
- **Remembering where you were.** When iOS ends Termios, every guest program
  ends with it. The next `termios keep NAME` says what was running, in which
  directory, and when it was last seen, and starts it again there, with the
  program's own "continue" option when one was recorded.

`termios keep` needs tmux (`apk add tmux`), which holds terminal sessions that
go on running with no terminal attached. When tmux is missing, the command
says so and installs nothing by itself.

## The three commands most people need

```sh
termios keep agent --resume 'my-agent --continue' -- my-agent   # start, or come back
termios keep agent                                                # come back later
termios keep list                                                 # what is kept
```

The first line starts `my-agent` in the current directory, in a tmux session
of its own, and attaches the terminal to it. Detach with **Ctrl-B then D**:
the program keeps running and the shell returns. The detach keys are shown
in the status line when a program starts. `termios keep agent` (or the same
first line again) attaches to the running program at once, without starting
anything.

`--resume` is optional. It names the command that continues the program's
previous work, for programs that have one (many coding agents have an option
to continue the last conversation). Without it, a restart runs the original
command again.

## After the app was stopped

When Termios was ended (closed from the app switcher, or ended by iOS while
in the background), the tmux server and the program are gone, but the record
of the program stays. The next `termios keep agent`:

1. prints one line, for example
   `termios keep: agent was running 'my-agent' in /root/project, last seen 2026-12-02 21:04; continuing with: my-agent --continue`;
2. starts the resume command (or, without one, the original command) in the
   recorded directory;
3. attaches the terminal.

`termios keep agent --fresh -- my-agent` ignores the record and starts anew;
add `--resume` again to keep a resume command. Giving a different command
than the recorded one also starts anew and replaces the record.

Every argument after `--` is part of the recorded command, and runs again
at each later start from the record: after the app was stopped when there
is no resume command, after the program ended by itself, at warm start, and
at auto resume. Text meant for one start only, such as a first instruction
for an agent program, goes in `--prompt` instead (see
[Text for one start](#text-for-one-start)).

What survives the app being stopped, and what does not:

| Kept | Lost |
|---|---|
| The record: name, directory, command, resume command, last seen | The program's memory: anything it had not written to disk |
| The working directory and every file in it | The screen contents and scrollback |
| The program's own saved state, which its resume command reads (for example a coding agent's conversation history) | Child processes, open connections, shells started inside it |

When the program ends by itself (you quit it), `termios keep NAME` starts the
original command again, not the resume command, and says that it ended. A
program that exits with an error leaves its last screen up until Enter is
pressed, so the message stays readable.

## The hint at login, and auto resume

The first interactive shell of an app launch prints one line for each kept
program that was stopped, for example

```text
kept: agent was stopped (/root/project). Resume with: termios keep agent
```

and later shells of that launch print nothing. A program that is still
stopped is named again at the next launch. A program that ended by itself
gets no line. The same lines come from `termios keep status --brief`, which
prints nothing when nothing was stopped.

The line comes from `/etc/profile.d/termios-setup.sh`, which runs
`termios-keep` (and through it one `tmux` call) at most once per app launch:
the app writes an identifier of the launch to `/run/termios/launch-id`, and
`.hinted` in the records folder holds the launch for which the hint was last
worked out. Every later shell reads those two short files with shell built-ins
and runs nothing. With nothing kept, or without tmux or `termios-keep`, the
script prints nothing. A shell that is not interactive never runs it. With an app that
has no `/run/termios/launch-id` (the Linux command-line runtime), the hint
is printed once after kept programs stopped, and `.hinted` is cleared when a
kept program starts.

`termios keep auto on` (off by default) goes one step further: when exactly
one program is stopped, that first shell says so and runs `termios keep NAME`
itself, which resumes the program and attaches; detaching returns to the
shell. It never does this in a shell that is not on a terminal or that came
in over SSH (`SSH_CONNECTION` set), and never with two or more programs
stopped. `termios keep auto off` turns auto resume off, and
`termios keep auto status` prints the setting.

"Last seen" is the last time `termios keep` saw the program running: when it
started, when a terminal attached or detached (tmux hooks), and each
`termios keep list` or `termios keep status`. Nothing polls. A program left
attached when the app was stopped may have run for some time after the time
shown.

## All commands

| Command | Effect |
|---|---|
| `termios keep NAME [--dir DIR] [--resume 'COMMAND'] [--fresh] [--snapshot[=require]] -- COMMAND...` | Attach to NAME when it runs; otherwise start COMMAND in DIR (default: the current directory), record it, and attach. `--snapshot` first takes a snapshot of DIR (see [A snapshot before a run](#a-snapshot-before-a-run)). |
| `termios keep NAME` | Attach, or restart the recorded program as described above. |
| `termios keep NAME [--dir DIR] [--resume 'COMMAND'] [--fresh] --detached [--prompt TEXT] [-- COMMAND...]` | Start and record the program as above, without attaching and without needing a terminal (from a job or a shortcut); without COMMAND, restart the recorded one. Exit 0 when started. When NAME is already running it is left as it is, with a message on standard error: exit 3 when COMMAND or `--prompt` was given (nothing was started; `send` types a line into the running program instead), 0 otherwise. With `--fresh` a running NAME is an error (exit 1): stop it first. See [Starting from a script](#starting-from-a-script). |
| `termios keep NAME ... --prompt TEXT ...` | Add TEXT as the last argument of the command this one start runs (the command, the resume command, or the recorded one); it is never recorded, so no later start runs it again (see [Text for one start](#text-for-one-start)). |
| `termios keep send NAME [--no-enter] [--settle MS] [--unless-screen ERE] [--] TEXT...`, `termios keep send NAME [--no-enter] [--settle MS] [--unless-screen ERE] -` | Type a line into the running program NAME, then press Enter (see [Sending a line to a kept program](#sending-a-line-to-a-kept-program)). Exit statuses in [Sending a line to a kept program](#sending-a-line-to-a-kept-program). |
| `termios keep screen NAME [--lines N]` | Print the text the running program NAME shows, or its last N lines (see [Reading what a kept program shows](#reading-what-a-kept-program-shows)). Exit statuses as for `send`. |
| `termios keep waiting NAME [TEXT]`, `termios keep waiting NAME --clear` | Mark the running program NAME as waiting for you, with TEXT (see [Waiting for you](#waiting-for-you)). Exit statuses as for `send` (3 to 5 aside). |
| `termios keep list` | Kept programs: state (`alive`, `stopped`, `ended`, and `warm`), last seen, directory, and command, and under a program that waits for you, `waiting for you` and its text. |
| `termios keep list --json` | The same as a JSON array for programs: `name`, `state`, `warm`, `attached` (whether a terminal is attached; `null` when not running), `readable` (the record), `last_seen` and `last_output` (seconds since 1970, or `null`), `directory`, `command`, `resume`, and `waiting` (a running program marked as waiting for you), `waiting_text`, and `waiting_since` (seconds since 1970, or `null`). Control characters are left out (C0 and C1; bidirectional controls stay, and the app replaces them), and bytes that are not valid UTF-8 are replaced. The command changes nothing, last seen included. [`termios sessions`](SESSIONS.md) reads it. |
| `termios keep status NAME` | For scripts: exit 0 running, 1 stopped with a record, 2 unknown. Prints the snapshot taken before the first start, when there is one, and the question of a program that waits for you. |
| `termios keep status --brief` | One line per kept program that was stopped (not ended by itself); nothing when there is none. Starts no tmux server, and runs no tmux at all when nothing is kept. |
| `termios keep auto on`, `off`, `status` | Auto resume at login, described above. Off by default. |
| `termios keep stop NAME` | End the program; the record stays, and the next `termios keep NAME` continues it with the resume command. |
| `termios keep forget NAME` | Remove the record of a program that is not running. |
| `termios keep warm NAME on`, `off` | Start NAME, detached, whenever the guest starts (see below). `termios keep warm NAME` prints the setting. |

Names use letters, digits, `_`, and `-`, and are not one of the subcommands
(`list`, `ls`, `status`, `send`, `screen`, `waiting`, `stop`, `forget`,
`warm`, `auto`, `help`). A program kept under a name that became a
subcommand later (`send`, `screen`, `waiting`) can no longer be reached.
`termios keep list` names its record on standard error, and renaming
`NAME.conf` (and `NAME.seen`) in the records folder keeps the program under
another name.
Exit status: 0 success, 1 failure, 2 usage error, 3 already running
(`--detached` with COMMAND), except for `status` and `send`.

Without a terminal (a script, or `ssh` without `-t`), `termios keep NAME --
COMMAND` starts the program detached and prints how to attach; attaching
needs a terminal (`ssh -t phone termios keep agent`).

## Starting from a script

Only one start of a NAME runs at a time. A start holds a lock, the
directory `.NAME.start` in the records folder, from the moment it finds
NAME not running until the program has started; a second start of the same
NAME waits for it, polling every 0.2 seconds for up to 60 seconds, and then
looks again. So two jobs that start one stopped NAME at the same moment
start it once. The first starts its command and exits 0, while the second
finds NAME running, starts nothing, and, with `--detached` and a COMMAND,
exits 3, so that it can hand its text to the running program with `send`
instead.

A lock whose holder has exited, or was taken in an earlier app launch, is
broken at once; one without a holder named in it is broken after 30 seconds.
When the wait runs out, the start exits 1 and starts nothing.

A start ends an existing session of NAME only when the program in it has
ended (the session left open until Enter is pressed); a session whose
program still runs is never ended by a start.

### Text for one start

`--prompt TEXT` adds TEXT as the last argument of the command that this
start runs, quoted once for the shell, and nowhere else:

```sh
termios keep agent --detached --resume 'my-agent --continue' --prompt 'run the tests' -- my-agent
```

- On a first start (or with a new command) it follows COMMAND:
  `my-agent 'run the tests'`.
- When the recorded program is continued with its resume command, it
  follows the resume command: `my-agent --continue 'run the tests'`. A
  resume command that ends in `;`, `&`, `|`, `(`, `)`, `{`, `}`, `<`, `>`,
  a backslash, or a comment cannot take TEXT, and the start is refused
  (exit 2) rather than run TEXT as a command or a file name.
- When the recorded program is started again (it ended by itself, or has no
  resume command), it follows the recorded command.

TEXT is never written to the record, so `list`, `list --json` and the
messages of later starts do not show it, and no later start, warm start or
auto resume runs it again. It is cleaned as `send` cleans a line (control
characters removed, newlines and tabs as spaces, at most 8,000 bytes); text
left with nothing but spaces is a usage error. When NAME is already
running, TEXT goes nowhere: `--detached` exits 3, and without it a warning
says so before attaching.

With these two steps, a script hands a dictated instruction to an agent
program that may or may not be running:

```sh
termios keep agent --detached --dir ~/project --resume 'my-agent --continue' --prompt "$text" -- my-agent
[ $? = 3 ] && printf '%s' "$text" | termios keep send agent --settle 1500 -
```

When the other start began only a moment earlier, the program may not read
its input yet; `--settle` makes `send` wait until its screen has stayed
the same for a while (see [Waiting for a program that is still
starting](#waiting-for-a-program-that-is-still-starting)).

## Sending a line to a kept program

`termios keep send` lets a script hand a line of text to a kept program, for
example a prompt to a coding agent left running:

```sh
termios keep agent --detached --resume 'my-agent --continue' -- my-agent || [ $? = 3 ]
termios keep send agent -- 'run the tests and summarise the failures'
git log -1 --format=%s | termios keep send agent -
```

The first line starts the program unless it already runs (exit 3, which the
`|| [ $? = 3 ]` accepts).

`send` types the text into the program as if it were pasted, then presses
Enter (not with `--no-enter`). The text is the words of TEXT joined by spaces
or, with `-` (or with no TEXT when standard input is not a terminal), standard
input. Before it is typed, the text is cleaned: control characters are removed
(C0, DEL, and C1, so escape sequences cannot be typed), each run of newlines and tabs becomes
one space (none at the start or end), and each byte that is not part of
valid UTF-8 becomes `?`. What is left may be at most 8,000 bytes; longer
text is a usage error (exit 2), never cut. Text that is left with nothing
but spaces, and standard input that is empty, are usage errors too, so that
a caller never presses a bare Enter by mistake; Enter alone is pressed only
for an empty argument given on purpose: `termios keep send agent ''`.

The text is typed as it is, so whatever the program makes of it applies.
Many line editors and agent programs take a backslash at the end of the
line as "continue on the next line", so the Enter that follows starts a new
line instead of submitting the text, and some give a leading `!`, `/`, or `#`
a meaning of their own. `termios keep` cannot know these rules; a caller that
passes on text from elsewhere removes or escapes such characters first.

The text goes to the pane that runs the kept program, whichever window or
pane is current in its session: another window opened there, by hand or by
the program itself (`tmux new-window`), never receives it. When that pane
is gone while the session stays, `send` exits 1, as for a program that is
not running. If the pane is in copy mode (left there after scrolling
back) or another tmux mode, `send` first leaves the mode, before the text
and again before Enter, so that both reach the program instead of the mode.

The text goes through a tmux buffer of the command's own, pasted with
bracketed paste when the program has turned it on (as most line editors and
coding agents do) and deleted at once; Enter follows as a key of its own
after 0.3 seconds, because a program that has just received a paste may
otherwise take the Enter as part of it. The text is never sent as tmux key
names.

Sends to one NAME take turns: each holds a lock (`.NAME.send` in the
records folder, broken like the start lock) from its text until its Enter,
so two jobs that send at the same moment type two lines, each with its own
Enter, never one merged line. A send waits up to 30 seconds for its turn,
and then exits 4 without sending anything.

**Whatever can run this command types into that program, with your authority
there.** A coding agent, a shell, or an editor does with a sent line whatever
it would do with a line you typed. Anything that runs as your guest user,
such as a job, a service, a shortcut, or an SSH login, can therefore act
through every kept program; there is no separate permission. Send only text
you would type yourself, and keep untrusted text (a web page, a message, a
file from elsewhere) out of a line sent to a program that can run commands.

### Waiting for a program that is still starting

A line sent a few seconds after a start can reach a program that is still
starting up, which may drop or garble it. `--settle MS` makes `send` wait
until the program's screen (as `termios keep screen` prints it) has stayed
the same for MS milliseconds (100 to 10,000) before it types anything:

```sh
termios keep send agent --settle 1500 -- 'run the tests'
```

`send` then reads the screen every 0.2 seconds, which costs one tmux call each
time, and gives up after 20 seconds with exit 5 ("not ready"), sending
nothing; a program whose screen keeps changing (a progress line, a
spinner) is never ready. This waiting happens in the send's turn, so a
second send waits for it. Without `--settle`, `send` types at once and
reads no screen.

### Not while the program asks a question

A program can be at a question of its own when a line arrives: a coding
agent asking whether it may run a command, with "Yes" highlighted, takes
the Enter that follows the text as the answer. `--unless-screen ERE` keeps
`send` from typing into such a screen: it reads the program's screen (as
`termios keep screen` prints it) just before the text and again just before
Enter, and when a line of it matches the extended regular expression ERE
(`grep -E`), it stops and exits 3:

```sh
termios keep send agent --unless-screen 'Do you want to (proceed|make this edit)' -- 'run the tests'
```

- A match at the first check sends nothing.
- A screen that cannot be read (tmux failed, or the pane went away between
  the checks) counts as a match: `send` refuses in the same way. So does a
  check that `grep` cannot finish (it exits 2, or prints an error).
- ERE is checked on one line of text before anything is read or typed: a
  pattern `grep -E` cannot use is a usage error (exit 2), and the message
  quotes what grep printed. A warning of GNU grep, such as
  `grep: warning: stray \ before /`, comes with a pattern it still uses,
  and does not count. BusyBox `grep` reads a pattern only once it has a
  line, so a check on empty input would let a broken pattern through.
- A match only at the second check (the question appeared while the text
  was being typed) leaves the text in the program's input without Enter,
  and the message on standard error says so.
- The second check also sees the typed text itself, so a pattern that the
  text can match makes that check refuse; anchor the pattern to the
  question's own wording.
- The checks sit next to the keys, but are not one step with them: a
  question that appears in the instant between the second check and Enter
  still gets the Enter.

### Exit status

`send` does not attach, does not start a program that is not running, and
does not change "last seen". Its exit status:

| Status | Meaning |
|---|---|
| 0 | Sent: the text was typed and Enter pressed (or only one of them, as asked). |
| 1 | NAME has a record but is not running: stopped, ended by itself and waiting for Enter, or its pane is gone. Nothing was sent. |
| 2 | A usage error (text longer than 8,000 bytes included), or nothing is kept as NAME. Nothing was sent. |
| 3 | Refused by `--unless-screen`: the screen matched. The message says whether the text was already typed (without Enter). |
| 4 | tmux failed. The message on standard error says whether the text was already typed without Enter, so that a caller does not type it twice. |
| 5 | Not ready: with `--settle`, the screen did not stay the same long enough within 20 seconds. Nothing was sent. |

## Reading what a kept program shows

`termios keep screen agent` prints the text that the program's pane shows,
read from the pane that runs the kept program (whichever pane is current),
as plain lines: colours and other control characters are removed, and the
empty lines at the bottom of the screen are left out. With `--lines N` it
prints the last N lines instead, from the scrollback too when N is more
than the screen holds (N from 1 to 99,999). The command attaches nothing,
types nothing, and changes nothing, last seen included, so a script can look at
the program without talking to the private tmux server itself.

Its exit statuses are those of `send` (3 aside): 0 printed (nothing at all
for an empty screen), 1 NAME has a record but is not running or its pane is
gone, 2 a usage error or nothing kept as NAME, and 4 tmux failed.

## Waiting for you

A kept program that needs an answer (an agent asking before a risky step)
can say so: `termios keep waiting NAME TEXT` marks the running program NAME
as waiting for you, with TEXT, the question, cleaned as `send` cleans its
line and at most 200 bytes. Inside the kept program `TERMIOS_KEEP` holds its
name, so a program marks itself with `termios keep waiting "$TERMIOS_KEEP"
"Apply the migration?"`. `termios keep list`, `termios keep status NAME`,
`list --json`, the [sessions screen](SESSIONS.md) and the
[widgets](WIDGETS.md) show the mark. A new mark replaces the old one.

The mark disappears by itself when the program next gets input: keys or the
mouse in its session (tmux's own record of activity in the session, later
than the mark, and not the activity of an attach), or a line from
`termios keep send`. It also disappears when the program ends, with `termios keep
stop` or a new start, and with `termios keep waiting NAME --clear`. Only a
running program can be marked: exit 1 when NAME has a record but does not
run, 2 for a usage error or nothing kept as NAME. The mark asks nothing
itself: to reach the phone, a program also asks with
`termios notify --ask` (or `phone_ask` of `termios mcp`).

## A snapshot before a run

`termios keep agent --snapshot -- my-agent` takes a [snapshot](SNAPSHOTS.md)
of the program's directory before the program first starts, named
`keep-agent-20261205T031500Z` (the record's name and the UTC time), prints
that name, and keeps it in the record, so `termios keep status agent` shows it.
A bad run is then undone with `termios snapshot restore
keep-agent-20261205T031500Z`. Re-attaching and restarting a recorded program
(with or without its resume command) take no snapshot. When
`termios-snapshot` is not installed, or the snapshot fails, `termios keep`
says so and starts the program anyway; with `--snapshot=require` it does not
start it.

The snapshot covers the program's directory only, not the whole guest, and
it is off by default because of what it costs. `termios-snapshot` is a
Python program: on the test runner's guest, Python alone takes about 0.4
seconds to start, and a snapshot of a tree of 32 entries and 10 MiB took 2.9
seconds ([measurements](SNAPSHOTS.md#measurements)). The first snapshot of a
larger project reads every file, so it takes longer with each file and byte;
later ones read only changed files, but still look at every file. A snapshot of the
whole guest would take far longer, so `--snapshot` never takes one. Without
`--snapshot`, a start costs nothing more than before.

## Terminals and window size

Several terminals can attach to the same program: the app's own terminal,
other screens, and SSH logins ([Log in from another computer](INBOUND_ACCESS.md)).
They all show the same screen, and keys typed in any of them reach the
program. The window follows tmux's `window-size` option, by default `latest`:
the size of the terminal that was used most recently, so rotating the phone
or typing on a laptop resizes the program for everyone.

`termios keep NAME` inside the kept program itself does nothing but say so;
inside another kept program it switches the terminal to NAME. Inside an
unrelated tmux session it runs nested, so the inner tmux takes Ctrl-B
pressed twice.

Kept programs run on a tmux server of their own (`tmux -L termios-keep`), so
`tmux kill-server`, `termios session`, and other tmux sessions do not touch
them. `tmux -L termios-keep ls` lists them as tmux sees them. The server reads
`~/.tmux.conf` as usual.

## Warm start

`termios keep warm agent on` starts the program, detached, every time the
guest starts, so it is already past its start-up when it is first wanted.
After an app restart it starts with the resume command, as
`termios keep agent` would. Warm start is off by default, and only programs
recorded with `termios keep` and then set to warm are ever started.

The guest starts with `/sbin/init`, which reads `/etc/inittab`. While at
least one program is warm, `/etc/inittab` has one more line:

```text
# termios keep: start the programs set to warm (termios keep warm NAME off removes it)
::once:/usr/local/bin/termios-keep _boot /root/.local/state/termios/keep
```

`termios keep warm NAME off` for the last warm program, or `termios keep
forget` on it, removes the line again, so with nothing warm the boot does no
extra work. Changing `/etc/inittab` needs root. The setting takes effect at the next guest start.

`init` runs the line as `root`. `_boot` starts the programs as the user who
owns the records folder it names, and only from records of that user: a
folder of a normal user never gets a program started as `root`, and a folder
that is a link, or one others may write to, starts nothing.

What warm start costs:

- **Memory**, all the time the app runs: the program's own memory (for a
  coding agent built on Node.js, often a few hundred megabytes) plus a few
  megabytes for tmux, whether or not the program is used. That memory counts
  against the app's limit, which iOS enforces by ending the app.
- **Processor time and battery at every guest start**: the program's whole
  start-up runs each time Termios launches, including launches iOS makes in
  the background for scheduled refreshes ([Background work](BACKGROUND.md)),
  where it competes with the work the launch was for.
- **Battery while idle**: whatever the program does while waiting (timers,
  network checks). A program that only waits for input costs little.

## Files

The records live in `~/.local/state/termios/keep` (or
`$XDG_STATE_HOME/termios/keep`), next to the [session journal](SESSION_JOURNAL.md),
in a directory only its user can read:

| File | Contents |
|---|---|
| `NAME.conf` | Directory, command, resume command, warm setting, `HOME` and `PATH` at the time of recording, and the snapshot taken before the first start |
| `NAME.seen` | Its modification time is "last seen" |
| `NAME.exit` | Present when the program ended by itself: its exit status and time |
| `NAME.waiting` | Present while the program is marked as waiting for you: the time of the mark and its text. Every read cleans the text as `termios keep waiting` does and cuts it at 200 bytes; a time that is not plain decimal (a leading zero, a sign, more than 10 digits) counts as none, so typed keys do not take that mark away |
| `NAME.attached` | Its modification time is when a terminal last attached (a tmux hook), so that an attach does not count as input for the mark |
| `NAME.pane` | The tmux pane that runs the program (`%` and a number), where `send` and `screen` go; only the run in that pane marks NAME as ended |
| `.NAME.send` | Present while a `send` to NAME types its line: the lock that makes sends take turns |
| `.NAME.start` | Present while a start of NAME runs: the lock described in [Starting from a script](#starting-from-a-script), with a `pid` file naming the start and its app launch |
| `.hinted` | The app launch for which the login hint was worked out; removed when a kept program starts |
| `auto-resume` | Present while auto resume is on |

A command may be at most 4,096 bytes as recorded (each argument quoted),
and so may a resume command; a longer one is a usage error and nothing is
recorded, so a record never holds a command that tmux cannot start. Where
`termios keep` prints a recorded command or directory on a terminal (`list`
and the messages of a start), control characters are removed and the text
is cut after 200 bytes with `...`; `list --json` gives them whole.

The record is read as text and never run as a script. It is replaced in one
step, so a full disk keeps the old record; when it cannot be written, the
program still starts and `termios keep` says the record was not saved. An
unreadable record never stops attaching to a running program; to restart a
stopped one, `--fresh` with the command writes a new record.

## Tests

`tools/keep/tests/unit.sh` checks arguments, records, and exit codes against
a tmux stub under dash and BusyBox sh. `tools/keep/tests/e2e.py` runs the
real guest and tmux on the Linux command-line runtime, boots it with
`/sbin/init`, and stops it by killing the runtime, as iOS ends the app. The
end-to-end test covers a cold start, re-attaching (timed), input after re-attaching, two terminals,
the restart with the resume command, `--fresh`, warm start on and off
across guest restarts, the login hint (none with nothing kept, once after
a restart), `status --brief` and its time with nothing kept, auto resume in
the console's login shell, `--snapshot` with a stand-in for
`termios-snapshot`, `--detached` and `send` from a script without a
terminal, `--prompt`, exit 3 and `screen`, and the exit codes.

`unit.sh` also starts one NAME twice at once,
breaks the locks left behind, and checks `--prompt`, `screen`, and the
options and exit statuses of `send`. Where the machine running `unit.sh`
has tmux, it also checks them against the real tmux: lines reaching a
program that reads its terminal, the bracketed paste, the separate Enter,
two starts and four sends at once, another window or pane current in the
session, copy mode, `--prompt` as the last argument of one start only,
`screen`, `--settle` with a program that is still starting, and
`--unless-screen` with a question on the screen before the text and one
that comes with it. The `Keep tests` workflow
(`.github/workflows/keep-tests.yml`) runs both on an AArch64 runner.
