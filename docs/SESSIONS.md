# Sessions dashboard

The sessions dashboard shows the long-running work in the guest on one screen,
with the questions programs are waiting on, and acts on both with a tap.
Coding agents and other long jobs run for hours, several at once: in terminal
sessions, as [kept programs](KEEP.md), as queued [jobs](JOB_SPOOL.md), or as
[busy work](BACKGROUND.md) that holds the app in the background. The dashboard
lists all of them, and `termios sessions` gives programs the same list.

## The screen

Open the session list (the **All Sessions** button at the right of the
tabs, or the sessions key on the key bar) and tap the gauge button in its
navigation bar. The screen has these groups:

| Group | Rows | Tap | Swipe and touch and hold |
|---|---|---|---|
| Questions | Questions asked with `termios notify --ask` that have no answer yet, with their text while the notification is shown | Answer with the question's own buttons, or a reply when the question takes one | Answer |
| Sessions | Each terminal session of the window: its number, title, the program in the foreground, time since the last output, directory; a check mark on the one shown | Switch to it | Close it; when a program other than the shell is in the foreground, after a confirmation that names it |
| Kept Programs | Each program kept with `termios keep`: running or stopped, attached or not, waiting for you and its question ([`termios keep waiting`](KEEP.md#waiting-for-you)), last output, directory | Attach in a new session (`termios keep NAME` typed into a session the app opens) | Attach in a session that is at its prompt (refused when a program has started there since); stop it, after a confirmation |
| Jobs | Queued and running jobs of the job spool: ID, state, label or template, start time | Show the last 40 lines of its output | Cancel it, after a confirmation |
| Busy | Busy jobs (`termios busy`), with their time and progress | | |

The footer shows the keep-alive mode, whether it holds the app now, and the
memory headroom: how much more memory the app may use before iOS ends it.
Questions and Busy appear only when they have rows. A group that cannot be
read says why in place of its rows, for example that tmux or Python is not
installed.

The screen refreshes while it is shown and stops when it is closed or the
app goes to the background. The app's own state (sessions, busy jobs,
questions, the footer) is read every 2 seconds; kept programs and jobs come
from running `termios sessions --json` in the guest. That command starts Python
for `termios job`, so it runs again 6 seconds after the previous run
ended. Pull down to refresh at once.

Every action needs a tap on the screen; nothing a guest program prints can
start one. Stopping, cancelling, and closing a session with a program in it
ask first, and the confirmation names the program by its checked name.

### Home Screen quick actions

Touching and holding the Termios icon on the Home Screen offers two quick
actions. **New Session** opens a new terminal session and shows it, as the
new-session key command does; when the action starts Termios, the session the
launch opens is that new session, and a new one is added only when the launch
brought back saved screens. **Sessions** opens this screen. Neither runs a
command or types anything, so neither needs a permission. The actions are set
by the app at each launch, so they appear after Termios has been opened once.

## termios sessions

```sh
termios sessions                  # a short table
termios sessions --json           # one JSON object, for programs
termios sessions --timeout 3      # give each guest tool at most 3 seconds
```

The command is read-only and always allowed: it shows only what a guest program
can already learn in the guest (it runs as root there), and nothing about the
phone, such as memory figures or paths outside the guest.

The command gathers four sources, each where it is cheapest and most
accurate:

| Source | Read by | From |
|---|---|---|
| Terminal sessions | the app | its own session list; the foreground program and its directory from the guest kernel, as `/proc` shows them |
| Busy jobs | the app | the keep-alive's list, as `termios busy list` prints it |
| Kept programs | a guest program | `termios keep list --json` |
| Jobs | a guest program | `termios job list --state incoming,running --json` |

`termios keep` and `termios job` run side by side, as programs of the user
who ran `termios sessions`, with that user's environment (`TERMIOS_SPOOL`
and `TERMIOS_KEEP_DIR` included). Each has 8 seconds, or `--timeout`
seconds (1 to 120); one that has not answered by then is killed and
reported as timed out, so a stuck tool delays the listing by at most that
time. The app's own part waits at most 3 seconds for the app.

`termios-sessions`, the app's part, lists only the sessions and busy jobs
when run by itself.

The exit status is 0 with a listing, even when a source failed (the listing
says which), and 2 for a usage error.

### The JSON report

```json
{
  "format": "termios-sessions/1",
  "time": 1764537600,
  "sessions": [{"id": 1, "title": "agent", "pid": 312, "program": "node", "program_pid": 340,
                "directory": "/root/project", "idle_seconds": 4, "state": "running", "active": true}],
  "kept": [{"name": "agent", "state": "alive", "warm": false, "attached": true, "readable": true,
            "last_seen": 1764537500, "last_output": 1764537596, "directory": "/root/project",
            "command": "'my-agent'", "resume": "my-agent --continue"}],
  "jobs": [{"id": "app-20261205T031500Z-0a1b2c3d", "state": "running", "label": "nightly",
            "command": "template nightly", "started": "2026-12-05T03:15:00Z"}],
  "busy": [{"id": 3, "label": "make -j4", "seconds": 42, "pid": 512}],
  "sources": {"keep": {"state": "ok", "detail": ""}, "jobs": {"state": "timeout",
              "detail": "termios-job did not answer in time"}}
}
```

| Field | Meaning |
|---|---|
| `sessions[].id` | The session's number in its window, as on its tab. |
| `sessions[].pid` | The session's login shell. |
| `sessions[].program`, `program_pid` | The leader of the terminal's foreground process group: the shell at its prompt, or the program it runs. |
| `sessions[].directory` | That process's working directory, or the directory the shell last reported. |
| `sessions[].idle_seconds` | Seconds since the terminal last printed; absent before any output. |
| `sessions[].state` | `prompt` or `running`, from the shell's prompt marks when it sends them. |
| `sessions[].active` | The session shown in its window. |
| `kept[]` | As `termios keep list --json` gives it (see [Kept programs](KEEP.md#all-commands)); `last_output` is the last output in its tmux window. |
| `jobs[]` | As `termios job list --json` gives it (see [Job spool](JOB_SPOOL.md)), for jobs in `incoming/` and `running/`. |
| `busy[]` | Busy jobs: ID, label, seconds since they began, and progress and process when known. |
| `sources.keep`, `sources.jobs` | `state` is `ok`, `timeout`, `missing` (the tool is not installed or cannot start, for example without Python), `failed` (it exited with an error; `detail` has its last message), `invalid` (its output was not what it should be), or `absent`. |

Times are seconds since 1970. Optional fields are left out when unknown.

### Text from the guest

Titles, program names, directories, commands, labels, and the text of
questions come from guest programs, which could try to make a row lie about
itself. The app and the command therefore clean this text before they show it,
and in the JSON report:

- each control character (C0 and C1, escape sequences included), each
  bidirectional control and isolate, each zero-width and other invisible
  format character, the line and paragraph separators, and the tag
  characters become U+FFFD, so they show instead of acting; a zero-width
  joiner inside an emoji sequence stays;
- text is cut to a fixed length (80 characters for titles, 160 for
  directories, which keep their end), with `…` where it was cut;
- kept program names and job IDs must be plain ASCII names (letters,
  digits, `.`, `_`, `-`), or the row is left out. They identify the row
  and are the only guest text that goes into a command the screen runs or
  types;
- on the screen, guest text inside the app's own sentences sits between
  directional isolates, so its direction cannot reorder the words around
  it, and the buttons' words and colours are always the app's;
- a question opens under the app's title "Question from a Program", with
  its text after "A Linux program asks:", and a reply is typed into a
  field titled "Reply to the Program", so a program cannot pass its
  question off as one from the app or the system;
- undecodable bytes in what a tool prints, and JSON escapes of lone
  surrogates (as Python writes for a file name that is not UTF-8), become
  U+FFFD; the rest of the list is still read.

The screen reads the report back from the guest with the same checks, as a
guest program could replace any of the tools it runs.

## Costs

The screen costs nothing while it is closed. While it is open, the app reads
its own state every 2 seconds, and every 6 seconds after the previous run it
runs `termios sessions` in the guest: one `sh`, one `tmux` call, and one
Python start for `termios job`, about a second of processor time under the
interpreter. `termios sessions` run by hand costs the same once.

## Tests

- `tests/guest-commands/unit.m` (the `Guest command tests` workflow, macOS):
  the cleaning of guest text, the source framing, the checks on each row,
  the report, the table, and the job output lines (`app/SessionsPure.m`).
- `tests/selftest-script/dispatch.sh` (the `Guest scripts` workflow): the
  guest side of `termios sessions` with stand-ins for its tools, including
  one that never answers.
- `tools/keep/tests/unit.sh` (the `Keep tests` workflow): `termios keep list --json`.
- `tests/sim/selftest.sh` (the `Simulator tests` workflow): `termios
  sessions --json` in the app is valid JSON, lists a kept program and a
  queued job the test made, and answers within its time limit when
  `termios keep` hangs.

The screen itself is compiled by the IPA build.
