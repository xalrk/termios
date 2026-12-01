# Job spool

iOS offers many ways to ask for work: Shortcuts automations, App Intents,
notification actions, the app coming to the foreground and background tasks.
None of them can run a guest command directly, and the app is suspended most
of the time. The job spool turns all of them into one mechanism. Anything that
wants work done writes a job file into a directory in the guest. A small
daemon in the guest, `termios-jobd`, picks jobs up whenever the guest is
running, runs them under a policy, and writes results that the requester or
the user reads later. `termios-job` adds, inspects and controls jobs, and
`termios-service` keeps the daemon (or any other long-running program)
running.

This covers the ground of Termux:Boot, Termux:Tasker, cron and at, for a
machine that is paused at unpredictable moments.

## Design

### Requirements that shape it

- **The guest stops without warning.** iOS freezes every guest process when
  the app is suspended and terminates the app when it needs memory. A job can
  be frozen for hours, and a job can be cut off half-way. Every state
  transition is therefore a single `rename(2)` in one filesystem, and every
  piece of daemon state lives in files, so a restarted daemon continues from
  what is on disk.
- **Time spent frozen is not work.** A timeout of ten minutes means ten
  minutes of running, so frozen time is detected and subtracted, and recorded
  in the result.
- **Missed schedule slots are not a backlog.** A job scheduled hourly that
  missed eight slots while the phone was in a drawer runs once when the guest
  resumes, unless its schedule says otherwise.
- **Idle cost is near zero.** The daemon runs on a battery under an
  interpreter, so when nothing is due it sleeps in one `select(2)` call and
  wakes only for work, a timer it needs, or a long safety poll.
- **Writers are untrusted in what they claim.** Anything that can write the
  spool can already run commands as the guest user, so the spool grants no new
  power; the daemon still refuses to amplify confusion (see
  [Threat model](#threat-model)).

### Language

`termios-jobd` and `termios-job` are one Python 3 program using only the
standard library; `termios-job` is a small loader for the same file. A fresh
Alpine guest needs `apk add python3` and nothing else. POSIX `sh` with BusyBox
was considered and rejected: a strict parser for a structured job file cannot
be written in `sh` without `eval`-like constructs, BusyBox `sh` has no
monotonic clock (needed to detect suspension), and managing several child
process groups, pipes with size caps, timers and signals in one `sh` process
is fragile. Python gives strict JSON parsing, `rename`, `flock`, `select`,
`fork`/`execve` with process groups and resource limits, and both clocks.

The program avoids the `subprocess` and `threading` modules and imports little,
which keeps start-up short under the interpreter.

`termios-service` is POSIX `sh`, because it runs from the login profile every
time a session opens and has to cost almost nothing there, and because a
supervisor that waits for one child is simple in `sh`.

### Job file format

Jobs are JSON objects, one per file. JSON was chosen over `key=value` because a
job's command is an argument vector, its environment a map and its retry
policy a small structure; encoding those in `key=value` needs escaping rules of
its own, which is where parsers disagree. Every producer has a JSON encoder:
the app (`NSJSONSerialization`), Shortcuts (Dictionary to text), Python, and
`jq` in the guest. The parser is strict: duplicate keys, unknown fields,
`NaN`, NUL characters, unpaired surrogates, non-UTF-8 bytes, wrong types and
values out of range are all rejected, and the file is limited to 64 KiB.

Each file names its format, `"format": "termios-job/1"`. A later version that
adds fields uses a new number, so an older daemon rejects a newer file instead
of silently ignoring what it does not understand.

### Spool layout

The spool is a directory, by default `~/.termios/spool`, with mode 0700:

| Path | Contents |
|---|---|
| `VERSION` | `termios-spool/1`. |
| `incoming/ID.job` | Submitted and waiting jobs. Writers create `incoming/.NAME.tmp`, then rename it to `ID.job`; names that start with a dot are never read. |
| `running/ID.job` | Claimed jobs. The claim is the rename from `incoming/`; exactly one renamer succeeds. |
| `running/ID.owner` | The claiming daemon's record, locked with `flock` while the job runs. |
| `running/ID.cancel` | Cancellation request. |
| `done/ID.job`, `done/ID.result` | Jobs that succeeded, with their result. |
| `failed/ID.job`, `failed/ID.result` | Jobs that failed, timed out, were cancelled, rejected or interrupted for good. |
| `scheduled/NAME.json`, `scheduled/NAME.state` | Recurring jobs and their last slot. |
| `state/ID.state` | Attempts and the next try time of a waiting or running job. |
| `inputs/ID.*` | Standard input text and trigger input of a job. |
| `keys/KEY` | Idempotency keys and the job that holds each. |
| `logs/ID.out`, `logs/ID.err` | Job output, each rotated once to `.1` at its size cap. |
| `logs/jobd.log` | Daemon messages. |
| `logs/audit.log` | One JSON line per accepted, rejected, started, finished, cancelled or removed job; kept in ten generations and never removed by `clean`. |
| `wake` | A FIFO. Writing a byte wakes the daemon. |
| `jobd.lock` | Held by the running daemon (single instance). |
| `spool.lock` | Held briefly around every claim and state change. |
| `jobd.json` | The running daemon's process ID, start time and watch method. |

Job IDs match `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`, so an ID is always a single
path component.

### Life of a job

1. A producer writes `incoming/.x.tmp` and renames it to `incoming/ID.job`, then
   writes a byte to `wake` without blocking (optional).
2. The daemon validates the file and applies policy. A rejected file moves to
   `failed/` with a result that says why. An accepted job gets a state file
   and an `accepted` audit line. A job with a `schedule` moves to `scheduled/`.
3. When the job is due (its `not_before` and retry time have passed) and its
   concurrency class has room, the daemon takes `spool.lock`, renames the job
   to `running/`, writes and locks `running/ID.owner`, and starts it.
4. When the process exits, the daemon writes `ID.result` into `done/` or
   `failed/` and renames the job file next to it, or moves the job back to
   `incoming/` with a later retry time.

### Running a job

The command runs with `execve`, never through a shell, in a new session and
process group, in the declared working directory, with an environment built
from a fixed base plus the declared variables, standard input from
`/dev/null`, a file or a text, resource limits set with `setrlimit`, and
standard output and error captured through pipes into size-capped logs. When
the main process exits, the rest of its process group is terminated.

A timeout sends `SIGTERM` to the process group, then `SIGKILL` after the grace
period. Cancellation does the same.

### Suspension

The daemon sleeps in `select` with a known timeout and reads the monotonic
clock before and after. If it wakes more than `gap_threshold` seconds (default
3) later than asked, the guest was frozen, or starved, for the difference. The
daemon records each such gap, adds it to the frozen time of every job running
at that moment, and measures timeouts in running time: wall time since start
minus frozen time. Changes of the wall clock that the monotonic clock did not
see are recorded separately as clock jumps and not subtracted. When the app's
gap log (`/run/termios/gaps.log`) exists, the line the app wrote for the same
suspension is copied into the result.

Because a sleeping daemon always has a timeout, a suspension is always seen
when the guest resumes, even with nothing running.

### Schedules and catch-up

A schedule is either `every` N seconds from an anchor or a five-field `cron`
expression in local time or UTC. When the daemon finds that one or more slots
have passed since the last one it handled, `catch_up` decides what happens:

| `catch_up` | Effect |
|---|---|
| `once` (default) | Run once now, whatever the number of missed slots. |
| `skip` | Run only if the latest slot is at most `grace` seconds old (default 60); otherwise wait for the next slot. |
| `all` | Run once per missed slot, at most `max_catch_up` times (default 10). |

Missed slots are counted in the schedule state. A slot whose previous run is
still waiting or running is skipped and counted as missed. Each run is an
ordinary job with ID `NAME.YYYYMMDDTHHMMSSZ` and idempotency key
`schedule:NAME:YYYYMMDDTHHMMSSZ`, so two daemons cannot both create it.

### Crash recovery

The daemon that runs a job holds an exclusive `flock` on `running/ID.owner`.
The lock disappears with the process, however it ends. At start-up and every
minute afterwards the daemon tries to take that lock for every job in
`running/` that it does not run itself; when it succeeds, the owner is gone,
and the job was interrupted. Leftover processes of the job's process group are
killed (their process start time is checked first, so a reused process ID is
left alone), and the job is retried or failed according to `on_interrupt`.
Interrupted runs are counted separately from failures and limited by
`max_interrupts` (default 3).

### Watching for new jobs

The daemon tries, in order: `inotifyd` from BusyBox watching `incoming/`
(used only after a self-test shows that it reports a new file within two
seconds), then the `wake` FIFO, then plain polling. With `inotifyd` or the FIFO
the safety poll runs every `poll_interval` seconds (default 30); with polling
alone every `fallback_poll_interval` seconds (default 5). In the TermiOS guest
inotify is a stub that never reports events, so the FIFO is the wake source
there.
