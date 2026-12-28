# Job spool

The job spool runs guest commands later: anything that wants work done writes a
job file into a directory in the guest (the Linux system in the app). A small
daemon in the guest, `termios jobd`, picks jobs up whenever the guest is
running, runs them under a policy, and writes results that the requester or
the user reads later. `termios job` adds, inspects, and controls jobs, and
`termios service` keeps the daemon (or any other long-running program)
running.

iOS offers many ways to ask for work: Shortcuts automations, App Intents,
notification actions, the app coming to the foreground, and background tasks.
Most of them cannot run a guest command directly (the Run Command action in
[Shortcuts](SHORTCUTS.md) can), and the app is suspended most of the time. The
job spool gives all of them one mechanism.

The spool and services together cover the ground of Termux:Boot, Termux:Tasker,
cron, and at, for a machine that is paused at unpredictable moments.

## Design

### Requirements that shape it

- **The guest stops without warning.** iOS freezes every guest process when
  the app is suspended and terminates the app when it needs memory. A job can
  be frozen for hours or cut off half-way. Every state transition is therefore
  a single `rename(2)` in one filesystem, and every piece of daemon state lives
  in files, so a restarted daemon continues from what is on disk.
- **Time spent frozen is not work.** A timeout of ten minutes means ten
  minutes of running, so frozen time is detected, subtracted, and recorded in
  the result.
- **Missed schedule slots are not a backlog.** A job scheduled hourly that
  missed eight slots while the phone was in a drawer runs once when the guest
  resumes, unless its schedule says otherwise.
- **Idle cost is near zero.** The daemon runs on a battery under an
  interpreter, so when nothing is due it sleeps in one `select(2)` call and
  wakes only for work, a timer it needs, or a long safety poll.
- **Writers are untrusted in what they claim.** Anything that can write the
  spool can already run commands as the guest user, so the spool grants no new
  power. The daemon still guards against amplification and confusion (see
  [Threat model](#threat-model)).

### Language

`termios-jobd` and `termios-job` are one Python 3 program using only the
standard library; `termios-job` is a small loader for the same file. A fresh
Alpine guest needs `apk add python3` and nothing else. POSIX `sh` with BusyBox
was considered and rejected: a strict parser for a structured job file cannot
be written in `sh` without `eval`-like constructs, BusyBox `sh` has no
monotonic clock (needed to detect suspension), and managing several child
process groups, pipes with size caps, timers, and signals in one `sh` process
is fragile. Python gives strict JSON parsing, `rename`, `flock`, `select`,
`fork`/`execve` with process groups and resource limits, and both clocks.

The program avoids the `subprocess` and `threading` modules and imports little,
which keeps start-up short under the interpreter.

`termios service` is POSIX `sh`, because it runs from the login profile every
time a session opens and has to cost almost nothing there, and because a
supervisor that waits for one child is simple in `sh`.

### Job file format

Jobs are JSON objects, one per file. JSON was chosen over `key=value` because a
job's command is an argument vector, its environment a map, and its retry
policy a small structure. Encoding those in `key=value` needs escaping rules of
its own, which is where parsers disagree. Every producer has a JSON encoder:
the app (`NSJSONSerialization`), Shortcuts (Dictionary to text), Python, and
`jq` in the guest. The parser is strict: duplicate keys, unknown fields,
`NaN`, NUL characters, unpaired surrogates, non-UTF-8 bytes, wrong types, and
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
| `failed/ID.job`, `failed/ID.result` | Jobs that failed, timed out, or were cancelled, rejected, or interrupted for good. |
| `scheduled/NAME.json`, `scheduled/NAME.state` | Recurring jobs and their last slot. |
| `state/ID.state` | Attempts and the next try time of a waiting or running job. |
| `inputs/ID.*` | Standard input text and trigger input of a job. |
| `keys/KEY` | Idempotency keys and the job that holds each. |
| `logs/ID.out`, `logs/ID.err` | Job output, each rotated once to `.1` at its size cap. |
| `logs/jobd.log` | Daemon messages. |
| `logs/audit.log` | One JSON line per accepted, rejected, started, finished, cancelled, or removed job; kept in ten generations and never removed by `clean`. |
| `wake` | A FIFO. Writing a byte wakes the daemon. |
| `jobd.lock` | Held by the running daemon (single instance). |
| `jobd.pid` | Only where `flock` is not supported: the running daemon's process ID, created with a hard link so that exactly one starting daemon claims it. |
| `spool.lock` | Held briefly around every claim and state change. |
| `jobd.json` | The running daemon's process ID, start time, and watch method. The daemon writes the same record to `pointer_file` for the app (see [Finding the spool](#finding-the-spool)). |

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
process group and in the declared working directory. Its environment is built
from a fixed base plus the declared variables, its standard input comes from
`/dev/null`, a file, or a text, and its resource limits are set with
`setrlimit`. Standard output and error are captured through pipes into
size-capped logs. When the main process exits, the rest of its process group is
terminated.

A timeout sends `SIGTERM` to the process group, then `SIGKILL` after the grace
period. Cancellation does the same.

### Suspension

The daemon sleeps in `select` with a known timeout and reads the monotonic
clock before and after. If it wakes more than `gap_threshold` seconds (default
3) later than asked, the guest was frozen, or starved, for the difference. The
daemon records each such gap, adds it to the frozen time of every job running
at that moment, and measures timeouts in running time: wall time since start
minus frozen time.

Time between two waits counts the same way when it exceeds the threshold by more
than the daemon's own processor time. A suspension that falls while the daemon
is working, which under the interpreter is a real share of each cycle, is
therefore seen as well. Changes of the wall clock that the monotonic clock did
not see are recorded separately as clock jumps and not subtracted. When the app's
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
still waiting or running is skipped and counted as missed. After more than
three days away, the missed `cron` slots of all but the last two days are
counted per day from the expression, and only the days that hold the latest
slots are walked.

A slot at a local time that a clock change skips runs that much later (02:30 on
the night clocks go forward by an hour runs at 03:30), and one at a time that
occurs twice when clocks go back runs once, at its first occurrence. Each run is
an ordinary job with ID `NAME.YYYYMMDDTHHMMSSZ` and idempotency key
`schedule:NAME:YYYYMMDDTHHMMSSZ`, so two daemons cannot both create it.

### Crash recovery

The daemon that runs a job holds an exclusive `flock` on `running/ID.owner`.
The lock disappears with the process, however it ends. At start-up and every
minute afterwards, the daemon tries to take that lock for every job in
`running/` that it does not run itself. When it succeeds, the owner is gone,
and the job was interrupted. Leftover processes of the job's process group are
killed (their process start time is checked first, so a reused process ID is
left alone), and the job is retried or failed according to `on_interrupt`.
Interrupted runs are counted separately from failures and limited by
`max_interrupts` (default 3).

The owner record also holds the app's launch ID (`app_launch_id`). When that ID
differs from the current one, or is missing while the current one is known,
the job ran before the app was relaunched: its processes ended with that
launch, so nothing is killed.

### Watching for new jobs

The daemon tries, in order: `inotifyd` from BusyBox watching `incoming/`
(used only after a self-test shows that it reports a new file within two
seconds), then the `wake` FIFO, then plain polling. With `inotifyd` or the FIFO
the safety poll runs every `poll_interval` seconds (default 30); with polling
alone every `fallback_poll_interval` seconds (default 5).

## Starting the daemon

The app installs `termios-job`, `termios-jobd`, and `termios-service` in
`/usr/local/bin` with its guest overlay, so `termios job`, `termios jobd`, and
`termios service` work in a new installation and after an app update.
`termios job` and `termios jobd` need Python 3 (`apk add python3`); `termios
service` needs only the shell. `termios-job` loads `termios-jobd` from its own
directory or from `/usr/local/bin`.

Nothing starts by itself. The daemon runs when the user starts it:

```sh
apk add python3
termios service add jobd -- /usr/local/bin/termios-jobd
termios service start jobd        # now
termios service enable jobd       # also whenever Linux starts and a session opens
termios job doctor
```

`termios service enable NAME` marks the service and adds two lines, each once.
The first is a profile hook that starts enabled services when a login shell
opens (see [Services](#services)). The second is a line in `/etc/inittab` that
starts the enabled services when Linux starts, as `termios keep`'s warm start
does ([Keep programs running](KEEP.md#warm-start)):

```text
# termios service: start the enabled services (termios service disable removes this with the last one)
::once:/usr/local/bin/termios-service _boot /root/.termios/services /root
```

The inittab line matters when iOS launches Termios in the background, for a
Shortcuts automation or a background refresh. No terminal session opens then,
so without this line a job queued by the app waits until the user next opens
Termios. `termios service disable NAME` for the last enabled service removes
the line again.

Changing `/etc/inittab` needs root; for another user,
`enable` says that the service starts only with a session. The line takes
effect at the next start of Linux; `termios service hook status` shows both the
hook and the line. `init` runs the line as `root`. Its `_boot` command starts
the services as the user who owns the services folder it names, and only the
services of that user, so a folder of a normal user never starts a service as
`root`, and a folder that is a link or that others may write to starts nothing.

A daemon started at every launch costs its start-up
under the interpreter and the memory of one Python process at every launch,
background launches included; idle, it costs almost no processor time (see
[In the Termios guest](#in-the-termios-guest)).

## Job file reference

```json
{
  "format": "termios-job/1",
  "id": "20261130T210405Z-3f2a9c1d",
  "argv": ["git", "-C", "/root/src/app", "pull", "--ff-only"],
  "cwd": "/root/src/app",
  "env": {"GIT_TERMINAL_PROMPT": "0"},
  "timeout": 1800,
  "retry": {"max": 2, "delay": 600},
  "class": "net",
  "origin": "termios-job (uid 0)",
  "notify": "failure",
  "idempotency_key": "sync-2026-11-30"
}
```

| Field | Type and limits | Meaning |
|---|---|---|
| `format` | `"termios-job/1"` | Required. |
| `id` | `[A-Za-z0-9][A-Za-z0-9._-]{0,63}`; equal to the file name without `.job` | Required. A job with a `schedule` is limited to 40 letters, digits, `-`, and `_`. |
| `argv` | 1 to 256 strings, 4096 bytes each, 64 KiB in all | The program and its arguments, run with `execve`. A program name without `/` is looked up in the configured `path`; a name with `/` must be absolute. |
| `script` | absolute path | Run as `/bin/sh SCRIPT`. The only way to give shell code. |
| `template` | name | Use `~/.termios/jobs.d/NAME.json`. The job may then give only `id`, `source`, `origin`, `input`, `not_before`, `idempotency_key`, `notify`, `label`, and `created`. |
| `cwd` | absolute path | Working directory; default the daemon user's home. |
| `env` | up to 64 names and string values | Variables to set. |
| `env_pass` | list of names | Variables copied from the daemon's own environment. |
| `stdin` | `{"file": PATH}` or `{"text": STRING}` (64 KiB) | Standard input; default `/dev/null`. |
| `input` | string, 64 KiB | Text from the trigger. Saved to a file named by `TERMIOS_JOB_INPUT`, and used as standard input when `stdin` is absent. |
| `timeout` | seconds, 0 for none | Running time allowed, excluding frozen time; default `default_timeout` (3600). |
| `kill_grace` | seconds, up to 600 | Time between `SIGTERM` and `SIGKILL` on timeout or cancellation; default 10. |
| `retry` | `{"max", "delay", "factor", "max_delay", "on", "exit_codes"}` | Up to `max` (default 0) further attempts after a failure listed in `on` (`exit`, `signal`, `timeout`; default all three), optionally only for the listed exit statuses. Attempt *n* waits `delay × factor^(n-1)` seconds (defaults 30 and 2), at most `max_delay` (3600). |
| `on_interrupt` | `retry` or `fail` | What happens when the daemon running the job disappears; default `retry`, at most `max_interrupts` times. |
| `not_before` | seconds since 1970, or `YYYY-MM-DDTHH:MM:SSZ` | Earliest start. |
| `schedule` | see [Schedules and catch-up](#schedules-and-catch-up) | Makes the job recurring: `{"every": SECONDS}` (at least 60) with an optional `anchor` time, or `{"cron": "M H DOM MON DOW", "tz": "local" or "utc"}`, plus `catch_up`, `grace`, `max_catch_up`, and `overlap` (`skip` or `queue`). |
| `class` | `[a-z0-9][a-z0-9_-]{0,31}` | Concurrency class; default `default`. |
| `origin` | text, 200 bytes, no control characters | Who asked for the job. Logged; never trusted. |
| `source` | `guest` or `app` | `app` marks a job written by the Termios app (see [App-side contract](#app-side-contract)). |
| `notify` | `never`, `failure`, `success`, `always` | When to post a notification through `termios notify`; default `never`. A job refused on arrival, such as one from the app naming a template that does not exist, counts as a failure, and its notification gives the reason. The notification names the job by its `label`, else its template, else its ID. |
| `keepalive` | boolean | Run the job under `termios-busy run` when available, so the app stays awake while it runs; default `true`. The wrapper is a shell script. A signal sent to the wrapper, as on a cancel or a timeout, is raised again and recorded as that signal. A command that a signal ends inside the wrapper is recorded as exit status 128 + N, because the shell cannot tell it from a command that exits with that status; `retry.on` then matches `exit`. |
| `idempotency_key` | `[A-Za-z0-9][A-Za-z0-9._:@+=,-]{0,127}` | A second job with the same key within `idempotency_window` (24 hours) is not run: `termios job add` prints the first job's ID, and a dropped file is recorded as `duplicate`. |
| `limits` | `cpu`, `as`, `data`, `stack`, `fsize`, `nofile`, `nproc`, `core` | Soft resource limits, set with `setrlimit`. |
| `nice` | 0 to 19 | Scheduling priority. |
| `log_max` | bytes | Size of each log before rotation; default `log_max` (1 MiB), at most `log_max_limit`. |
| `label` | text, 100 bytes | Display name. |
| `created` | time | When the producer wrote the job (informational). |
| `condition` | `{"argv": [...], "recheck": SECONDS, "timeout": SECONDS}` | A command run before the job. A non-zero exit defers the job by `recheck` seconds (default 300) without counting an attempt. |

The job's environment holds `PATH` (from the configuration), `HOME`, `USER`,
`LOGNAME`, `SHELL=/bin/sh`, `TERM=dumb`, `LANG`, `LC_ALL`, `TZ`, and `TMPDIR`
when the daemon has them, the `env_pass` and `env` variables, and
`TERMIOS_JOB_ID`, `TERMIOS_JOB_ATTEMPT`, `TERMIOS_JOB_SPOOL`,
`TERMIOS_JOB_ORIGIN`, `TERMIOS_JOB_INPUT`, and, for scheduled runs,
`TERMIOS_JOB_SLOT`. Names starting with `TERMIOS_JOB_` cannot be set by a job.

### Result file

`done/ID.result` and `failed/ID.result` are JSON objects with format
`termios-job-result/1`. A result file means that the job is finished, because
the result is written before the job file moves next to it.

| Field | Meaning |
|---|---|
| `state` | `succeeded`, `failed`, `timed_out`, `cancelled`, `interrupted`, `rejected`, or `duplicate`. |
| `reason` | Why it did not succeed. |
| `exit_code`, `signal` | Of the last attempt. |
| `attempts` | One object per attempt: `n`, `started`, `ended`, `wall_s`, `active_s` (running time), `suspended_s` (frozen time), `gaps` (each with `at`, `seconds`, `source` and, when the app's gap log had a matching line, `app`), `exit_code`, `signal`, `outcome`, `stdout_bytes`, `stderr_bytes`, `log_rotations`. Interrupted attempts have `outcome: "interrupted"`. |
| `interrupts`, `suspended_s` | Totals over the attempts. |
| `origin`, `source`, `label`, `accepted`, `finished`, `slot` | As submitted; times in UTC. |
| `logs` | Paths of the standard output and error logs. |
| `duplicate_of`, `submitted_id`, `previous` | For duplicates, for rejected files whose ID was taken, and for jobs run again with `termios job retry`. |

## Commands

### termios job

```sh
termios job add [OPTIONS] [--] PROGRAM [ARG...]
termios job add [OPTIONS] --script FILE
termios job add [OPTIONS] --template NAME
termios job add --file JOB.json        # or --file - for standard input
termios job list [--state STATES] [--json]
termios job status ID [--json]
termios job logs ID [--stderr|--all] [-f]
termios job cancel ID
termios job retry ID
termios job wait ID [--timeout D]
termios job schedule list [--json]
termios job schedule add NAME (--every D | --cron SPEC [--utc]) [OPTIONS] [--] PROGRAM [ARG...]
termios job schedule show NAME
termios job schedule remove NAME
termios job template list | show NAME | remove NAME
termios job template add NAME [OPTIONS] [--] PROGRAM [ARG...]
termios job clean [--older-than DAYS] [--all] [--dry-run]
termios job doctor [--json]
```

`add` prints the new job's ID. Its options map to the job fields: `--id`,
`--label`, `--origin`, `--class`, `--cwd`, `--env NAME=VALUE`, `--pass-env
NAME`, `--stdin-file`, `--stdin-text`, `--input`, `--timeout`, `--kill-grace`,
`--retry N`, `--retry-delay`, `--retry-factor`, `--retry-max-delay`,
`--retry-on`, `--retry-exit-codes`, `--on-interrupt`, `--not-before TIME|+D`,
`--notify`, `--no-keepalive`, `--key`, `--limit NAME=VALUE`, `--nice`,
`--log-max`, `--condition-script FILE`, and `--condition-recheck`; schedules
add `--every`, `--cron`, `--utc`, `--catch-up`, `--grace`, `--max-catch-up`,
`--overlap`, and `--replace`. Durations are written `90`, `90s`, `5m`, `2h`, or
`1d`. `--wait` waits for the job, and `--print` prints the job instead of
queueing it. Options end at the first operand or at `--`.

`add` checks the job and the policy before queueing it, so a refused job
fails at once. The daemon checks again when it accepts the file.

`status` shows the state: `submitted` (not yet seen by the daemon), `queued`,
`waiting` (for `not_before`, a retry, or a condition), `running`,
`checking-condition`, `scheduled`, or the final state. `cancel` removes a
waiting job at once and asks the daemon to stop a running one. `retry` runs a
finished job again under the same ID, or a waiting job now. `wait` polls once
a second.

| Status | Meaning |
|---|---|
| 0 | Success; for `wait` and `add --wait`, the job succeeded. |
| 1 | The job failed, timed out, or was cancelled or rejected; or `doctor` found a failure. |
| 2 | Usage error or invalid job. |
| 4 | `wait` timed out. |
| 5 | Refused by policy: `allow_command`, `allow_dir`, a denied variable, `max_pending`, `app_jobs`. |
| 7 | No such job. |
| 8 | Wrong state for the request, such as cancelling a finished job. |

### termios jobd

```sh
termios jobd [--spool DIR] [--config FILE] [--once] [--verbose]
termios jobd --check [--config FILE]
```

Without `--once`, the daemon runs until `SIGTERM` or `SIGINT`. It then stops
starting jobs, sends `SIGTERM` to running ones (at most 5 seconds of grace
before `SIGKILL`), and moves them back to `incoming/` as interrupted, so they
run again on the next start. With `shutdown = wait` the daemon waits for them
instead, and a second signal interrupts them. `SIGHUP` reloads the
configuration, and `SIGUSR1` makes the daemon scan at once.

With `--once`, the daemon handles every job that is due, waits for those jobs,
and exits, which suits a foreground trigger and tests.

The exit status is 0 after a clean stop, 2 for a usage or configuration error,
and 3 when another daemon holds the spool.

The spool and configuration paths can also come from `TERMIOS_SPOOL` and
`TERMIOS_JOBS_CONF`. `TERMIOS_JOBD_TEST_CLOCK` names a file holding a number of
seconds added to both clocks; the tests use it to simulate suspensions.

## Configuration

`~/.termios/jobs.conf` holds `key = value` lines; `#` starts a comment.
Unknown keys and invalid values stop the daemon with an error, so a typing
mistake never leaves a policy silently unapplied. `termios jobd --check`
validates the file.

| Key | Default | Meaning |
|---|---|---|
| `allow_command` | none | Repeatable. When present, the resolved program (or script) of every job must match one of these absolute paths or `fnmatch` patterns, such as `/root/jobs/*`. |
| `allow_dir` | none | Repeatable. When present, `cwd`, `script`, and `stdin.file` must be inside one of these directories (after resolving symbolic links). |
| `env_deny` | none | Repeatable patterns of variable names jobs may not set. While `allow_command` is present, `LD_*`, `PATH`, `IFS`, `ENV`, `BASH_ENV`, `PYTHON*`, `PERL5*`, `PERLLIB`, `NODE_OPTIONS`, `NODE_PATH`, `RUBYOPT`, `RUBYLIB`, `GIT_*`, `SHELLOPTS`, and `PS4` are denied as well. |
| `app_jobs` | `templates` | Jobs marked `"source": "app"`: `templates` (only templates), `argv` (any job), `off` (none). |
| `max_running` | 2 | Jobs running at once. |
| `class.NAME.max_running` | none | Jobs of class NAME running at once. |
| `max_pending` | 100 | Waiting jobs; more are rejected. |
| `accept_rate`, `accept_burst` | 30 per minute, 60 | Rate at which the daemon accepts new job files; files beyond it are rejected. Scheduled runs are exempt. |
| `default_timeout`, `max_timeout` | 3600, 604800 | Seconds of running time. |
| `default_kill_grace` | 10 | Seconds between `SIGTERM` and `SIGKILL`. |
| `max_interrupts` | 3 | Reruns after interruptions. |
| `idempotency_window` | 86400 | Seconds a key stays taken. |
| `log_max`, `log_max_limit` | 1 MiB, 16 MiB | Default and largest per-log size before rotation. |
| `keep_days`, `keep_max` | 7, 500 | Finished jobs older than this, or beyond this number, are removed with their logs. The audit log is kept separately. |
| `audit_max`, `audit_keep` | 256 KiB, 10 | Audit log size and generations. |
| `watch` | `auto` | `auto`, `inotify`, `fifo`, or `poll`. |
| `poll_interval`, `fallback_poll_interval` | 30, 5 | Seconds between scans with and without a wake source. |
| `gap_threshold` | 3 | Seconds of lateness that count as a suspension. |
| `shutdown` | `interrupt` | `interrupt` or `wait`. |
| `kill_leftovers` | `yes` | Stop processes a job left behind in its process group. |
| `notify` | `auto` | `auto` uses `termios notify` when it answers `-h`; `off` never notifies. |
| `notify_per_hour` | 30 | Notifications posted per hour at most. |
| `busy`, `busy_wrapper` | `auto`, `termios-busy run --label {label} --no-notify --` | The keep-alive wrapper, used when its program answers `-h` with status 0. A helper that does not answer `-h` within 5 seconds at start-up is asked again a minute later, up to five times. |
| `app_gap_log` | `/run/termios/gaps.log` | The app's suspension log, read when present. |
| `app_launch_id` | `/run/termios/launch-id` | The app's per-launch ID, stored with each running job; leftover processes are killed only within the same launch. |
| `pointer_file` | `~/.termios/jobd.json` | Where the daemon announces its spool to the app; empty to disable. A clean stop keeps the file and adds `stopped`. Its directory must belong to the daemon's user and be closed to writes by others (it is created with mode 0700); the file has mode 0600. `/run/termios` is the app's read-only directory and cannot hold it. |
| `path` | `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` | `PATH` for jobs and for finding programs. |
| `spool`, `templates` | `~/.termios/spool`, `~/.termios/jobs.d` | Locations. |

## App-side contract

This section specifies what the Termios app writes when an iOS trigger (a
Shortcuts automation, an App Intent, a notification action, a background task)
asks for guest work, and what the daemon then guarantees. The Shortcuts action
Queue Job implements it ([Queue Job from Shortcuts](#queue-job-from-shortcuts)),
behind the permission "Allow Shortcuts to queue jobs".

### Finding the spool

1. Read `/root/.termios/jobd.json` (for sessions that run as another user,
   `.termios/jobd.json` in that user's home) through the guest filesystem. When
   the file parses, has `"format": "termios-jobd-status/1"`, and its `spool` is a
   directory owned by its `uid`, use its `spool`, `wake`, and `uid`.

   The daemon is running only when the file's `pid` is a live guest process whose
   command line contains `termios-jobd`: the file outlives a daemon that was
   killed (a clean stop adds `stopped` with the time), and process IDs are reused
   after the app restarts. Otherwise the job waits in that spool until the daemon
   starts.

   When the session user is not root, the file must be a regular file of that
   user and its `uid` that user's; the app writes with root's rights and never
   follows such a user into another user's directory.
2. Otherwise use `/root/.termios/spool` with uid 0. If that directory does not
   exist, the app may create it and its `incoming` directory with mode 0700 and
   owner uid 0; the job then waits until the daemon first starts.

### Writing a job

1. Write the file through the guest VFS (as `guest_write_file` does), owned by
   the spool's uid with mode 0600. The daemon rejects files owned by another
   user.
2. Choose an ID of the form `app-YYYYMMDDTHHMMSSZ-XXXXXXXX` (UTC time and eight
   random hexadecimal digits).
3. Write the content to `incoming/.app-ID.tmp`, then rename it to
   `incoming/ID.job`. Never write `ID.job` in place.
4. Wake the daemon: open `wake` with `O_WRONLY | O_NONBLOCK`, write one byte,
   and close it. `ENXIO` (no daemon) and `EAGAIN` (already woken) are not
   errors.

The content is a UTF-8 JSON object of at most 64 KiB:

```json
{
  "format": "termios-job/1",
  "id": "app-20261130T210405Z-3f2a9c1d",
  "source": "app",
  "template": "charger-tests",
  "origin": "shortcut-automation:Charger connected",
  "input": "optional text passed by the shortcut",
  "idempotency_key": "app.charger-tests.2026-11-30",
  "notify": "failure",
  "created": "2026-11-30T21:04:05Z"
}
```

- `"source": "app"` marks the job as coming from the app. Under the default
  `app_jobs = templates`, such a job may only name a template that the guest
  user created in `~/.termios/jobs.d/`, plus the fields listed for templates.
  The command itself never comes from outside the guest.
- `origin` is `KIND:NAME`, with KIND one of `shortcut`, `shortcut-automation`,
  `intent`, `notification-action`, `background-task`, or `url`, and NAME the
  shortcut, intent, or action name, without control characters, at most 200
  bytes.
- `idempotency_key` lets a trigger that fires twice (an automation that runs
  again, a retried intent) be recorded once; derive it from the trigger and
  its date.
- With `app_jobs = argv`, the guest user allows the app to send full jobs
  (`argv`, `cwd`, and the other fields). The app's permission system must then
  show the exact command before the first run.

### Reading the outcome

| Path | Meaning |
|---|---|
| `incoming/ID.job` | Waiting. |
| `running/ID.job` | Running. |
| `done/ID.result` | Succeeded. |
| `failed/ID.result` | Any other final state, including `rejected` with a `reason` and `duplicate` with `duplicate_of`. |

An App Intent has about 30 seconds: it can write the job, wake the daemon,
poll for the result for a few seconds, and otherwise return "queued as ID".
To cancel, the app creates `running/ID.cancel` for a running job, or runs
`termios job cancel ID` in the guest.

### What the daemon guarantees

- Every file in `incoming/` is either accepted or moved to `failed/` with a
  result that says why, and an audit line records the decision with the
  origin claim.
- A job runs at most once at a time: the claim is a rename, and exactly one
  process wins it.
- A job interrupted because the app was terminated runs again when the daemon
  next starts (at most `max_interrupts` times, unless `on_interrupt` is
  `fail`). Delivery is therefore at least once; the idempotency key prevents
  duplicates from repeated triggers.
- Time during which the app was suspended does not count against the job's
  timeout and is recorded in the result.
- Nothing runs from an app job except a template defined in the guest, unless
  the guest user configured `app_jobs = argv`.
- No timing is guaranteed: a job runs while the guest runs. A job the app
  wants finished in the background needs the app to stay awake, which the
  daemon requests through `termios-busy` when that command exists.

### Queue Job from Shortcuts

The Shortcuts action Queue Job ([Shortcuts](SHORTCUTS.md#queue-job)) is the
app's writer. Its parameters are the template name, optional input text, an
optional idempotency key, and Notify (never, on failure, or always). The action:

1. refuses the request unless Settings > Permissions > Allow Shortcuts to queue
   jobs (`shortcuts.jobs`) is Always. That permission is off by default, needs
   Face ID, Touch ID, or the passcode to raise, and is refused in safe mode; on a
   locked phone the action also needs Allow Shortcuts to run commands while the
   phone is locked (`shortcuts.locked`). The message names the setting;
2. waits up to 15 seconds for Linux when iOS launched Termios in the background
   for the action;
3. finds the spool as above, for the user the terminal logs in as, creating
   `~/.termios/spool/incoming` when it is missing;
4. writes `incoming/.app-ID.tmp` with mode 0600, owned by the spool's user,
   renames it to `incoming/ID.job`, and writes one byte to `wake`;
5. returns the job ID, and says whether the job waits because no daemon runs;
6. records the job ID, the template name, and the input's length in the app's
   own event log (`events.log` under `/run/termios`), which guest programs can
   read and cannot change, unlike the spool's `audit.log`.

The job has `"source": "app"` and `"origin": "intent:Queue Job"`; it never has
`argv`, `script`, or `cwd`. Under the default `app_jobs = templates` the daemon
runs it only when `~/.termios/jobs.d/NAME.json` exists, and otherwise records
it as `rejected`. The action does not wait for the job: `termios job status ID`
in the guest, or a notification when Notify asks for one, gives the outcome.

A template decides what its input can do. One that runs the input through a
shell, such as `sh -c "$(cat)"`, lets every shortcut that can use Queue Job run
any command as the spool's user; such a template turns the permission into
Allow Shortcuts to run commands. Templates that treat the input as data (a
file name to look up, text to append) keep the permission narrow.

### Marking the origin

The `source` field is a claim: any guest program can write the same bytes. The
claim needs no protection, because it only selects the stricter policy. A guest
program that writes `"source": "app"` gets fewer permissions than it already
has.

## Threat model

The assets to protect are the guest user's files and the commands that user may
run, the app's standing with iOS (battery, notifications), and the integrity of
the audit trail.

The spool lives in the guest, owned by the guest user, mode 0700. Anything
that can write to it can already run commands as that user, so the spool grants
no new privilege to guest programs. The risks are of amplification and
confusion:

| Risk | Measure |
|---|---|
| A trigger from outside the guest (a Shortcut, a notification action) carries attacker-chosen text, for example from a message that fired an automation. | App jobs run only guest-defined templates by default; outside text arrives as `input`, as data in a file and on standard input, never as arguments or code. |
| A job field is evaluated by a shell. | No field is ever passed to a shell; commands run with `execve`. Shell code is possible only through a script file the user wrote. |
| A malformed or hostile file confuses the parser or the daemon. | Strict parsing (unknown fields, duplicate keys, NUL, non-UTF-8, size, ranges); files opened with `O_NOFOLLOW` and `O_NONBLOCK` and checked to be regular files owned by the daemon's user; IDs are a single path component; there is no field that names a log path; temporary files are never read. |
| Paths escape where the user expects. | Paths must be absolute and normalised (no `.` or `..`); with `allow_dir`, symbolic links are resolved before the check. |
| An allow-listed program is steered by its environment. | While `allow_command` is set, variables that load code (`LD_*`, `PYTHON*`, `GIT_*`, and others) are denied. Arguments are not restricted: an allow-listed program that executes its arguments, such as `git -c core.sshCommand=...`, still can. For strict setups, allow only wrapper scripts and use templates. |
| A runaway producer fills the disk or the run queue. | `max_pending`, `accept_rate`, log size caps with one rotation, `keep_days` and `keep_max`, and a per-scan limit. |
| Notifications are used for spam or deception. | Notifications are opt-in per job, rate-limited, and carry the app's "From a Linux program" subtitle; the text is the job's label and state, without control characters. |
| Another guest user writes into the spool. | The daemon refuses a spool that is not owned by its user or is writable by others, and rejects files owned by other users. |
| The audit trail is lost. | `audit.log` is rotated in ten generations, separately from job logs and from `clean`. A user who controls the spool can still edit it; it is a record, not evidence. |
| A crashed daemon leaves a job running twice. | Before rerunning an interrupted job, the leftover process group is killed, after checking its process start time so that a reused process ID is left alone. Nothing is killed for a job of an earlier app launch. |

Out of scope: protection against the guest user (who owns the spool), and
against code running in the app itself.

## Services

`termios service` keeps long-running programs going in a guest without an init
system: the job daemon, an SSH server, or any other command.

```sh
termios service add NAME [--restart always|on-failure|no] [--cwd DIR] [--env NAME=VALUE]...
                [--backoff-min S] [--backoff-max S] [--stop-timeout S] [--log-max BYTES]
                [--replace] -- PROGRAM [ARG...]
termios service start|stop|restart|status|enable|disable|logs|remove NAME
termios service list
termios service autostart
termios service hook install|remove|status
```

Each service is a directory `~/.termios/services/NAME/` with the command (one
argument per line, never passed through a shell), its variables, settings, the
supervisor's and the program's process IDs, a state file, and a log.

`start` runs a supervisor in a new session. The supervisor starts the program,
waits for it to end, and restarts it when the policy says so (`on-failure` by
default). Before a restart it waits 1 second at first, doubling up to
`--backoff-max` (300) while the program keeps failing within a minute.

`stop` sends `SIGTERM` and, after `--stop-timeout` seconds (30), `SIGKILL`.
Every command is idempotent: starting a running service or stopping a stopped
one succeeds. Process IDs are checked
against `/proc/PID/cmdline`, because the guest reuses them after the app
restarts.

`enable` marks a service for `autostart` and installs a profile hook (in
`/etc/profile.d/termios-service.sh` when writable, otherwise in
`~/.profile`) that runs `termios service autostart` when a login shell starts,
and the `/etc/inittab` line described in
[Starting the daemon](#starting-the-daemon). Termios opens login shells, so
enabled services start with Linux and, at the latest, with the first session
after the app launches.

Concurrent sessions start each service once: a supervisor holds an exclusive
`flock` on the service's `run.lock` for as long as it runs, and a second
supervisor exits at once. The kernel releases the lock when the supervisor exits
or is killed, so a crash never leaves a service unable to start. Without a
`flock` program (BusyBox and util-linux both have
one) a lock directory, created with `mkdir`, is held from the check until the
new supervisor has written its process ID; a lock left by a starter that is
gone is removed only under a second lock directory, so two starters that find
it at the same moment cannot both proceed. Two starts close together, of the
service or of `termios jobd` itself, leave exactly one daemon.

BusyBox init runs the `/etc/inittab` line without `TZ` and with a `PATH` that
lacks `/usr/local`. The boot start sets `PATH` as a login session has it, and
`TZ` to the zone of a session the app has opened in this launch or, when there
is none yet, to the zone recorded in `~/.termios/services/.tz`. `start`,
`enable`, and `autostart` record the session's `TZ` there, so scheduled jobs of
a daemon started at boot follow the phone's time zone.

`status` exits 0 when the service runs, 3 when it does not, 4 for an unknown
service, and 2 for a usage error. The log is rotated to `log.1` at
`--log-max` bytes (1 MiB) when the program starts or restarts, and checked
once a minute while it runs: a larger log is then copied to `log.1` and
emptied in place, so the program keeps writing to it.

### Server services

These are ready-made definitions for servers from Alpine's packages. Nothing is
installed or started until these commands run, and each server listens on
the loopback address only.

TCP ports on 127.0.0.1 can be reached by other apps on the phone while Termios
runs ([Residual risks](GUEST_POLICY.md#residual-risks)), so Redis and PostgreSQL
ask for a password over TCP. The password is random, generated once, kept in a
file of mode 600, and never typed on a command line. The workflow
`.github/workflows/service-tests.yml` runs each definition in the guest
under the interpreter and checks that the server answers, and that it
refuses a TCP connection without the password.

#### Redis

```sh
apk add redis
(umask 077; printf 'requirepass %s\n' "$(head -c 24 /dev/urandom | base64)" > /etc/redis-auth.conf)
termios service add redis -- redis-server /etc/redis-auth.conf --bind 127.0.0.1 --port 6379 \
  --dir /var/lib/redis --ignore-warnings ARM64-COW-BUG
termios service start redis
REDISCLI_AUTH=$(sed -n 's/^requirepass //p' /etc/redis-auth.conf) redis-cli ping    # PONG
termios service stop redis
```

The second line writes a random password to `/etc/redis-auth.conf`, a
configuration file of mode 600 that the server reads at start. `redis-cli`
takes the password from the `REDISCLI_AUTH` environment variable, so it never
appears in a command line, a process list, or the shell's history. Without the
password, Redis answers `NOAUTH Authentication required`.

Redis runs as the user the service belongs to. On AArch64 it refuses to start when
it cannot test the kernel for a copy-on-write bug of some Linux versions, and
that test does not run in the guest; `--ignore-warnings ARM64-COW-BUG` lets
it start. The data, `dump.rdb`, is in `/var/lib/redis`, and the server's log
is the service's log, `~/.termios/services/redis/log` (`termios service logs
redis`). `termios service enable redis` also starts it whenever Linux starts.

#### nginx

```sh
apk add nginx
printf 'server {\n\tlisten 127.0.0.1:8080;\n\troot /var/lib/nginx/html;\n}\n' \
  > /etc/nginx/http.d/default.conf
sed -i 's/^worker_processes .*/worker_processes 1;/' /etc/nginx/nginx.conf
termios service add nginx -- nginx -g 'daemon off;'
termios service start nginx
wget -qO- http://127.0.0.1:8080/    # /var/lib/nginx/html/index.html
termios service stop nginx
```

The `printf` line replaces the file `/etc/nginx/http.d/default.conf`, and with
it a site already edited there. Alpine's default site listens on port 80 of
every address; the new one listens on 127.0.0.1, port 8080, and serves the files
in `/var/lib/nginx/html`. This site serves static files and asks for no
password.

The `sed` line sets `worker_processes 1;` in `/etc/nginx/nginx.conf` (the
directive cannot also be given with `-g`, which nginx then refuses as a
duplicate). Alpine's setting, `auto`, starts one worker per processor, and each
worker is a process the interpreter runs, which costs memory and battery.
`daemon off;` keeps nginx in the foreground, as a service needs.

The master process runs as `root` and its worker as the `nginx` user. Requests and errors go to `/var/log/nginx/access.log` and
`/var/log/nginx/error.log`; the service's log, `~/.termios/services/nginx/log`,
gets what nginx prints before those files are open. Each worker logs
`io_setup() failed (38: Function not implemented)` as it starts: the guest
kernel has no asynchronous file I/O, and nginx goes on without it.

#### PostgreSQL

```sh
apk add postgresql
su postgres -s /bin/sh -c 'umask 077; head -c 24 /dev/urandom | base64 > /var/lib/postgresql/password'
su postgres -s /bin/sh -c 'initdb -D /var/lib/postgresql/data -U postgres --auth-local=trust \
  --auth-host=scram-sha-256 --pwfile=/var/lib/postgresql/password'
(umask 077; printf '127.0.0.1:5432:*:postgres:%s\n' "$(cat /var/lib/postgresql/password)" > ~/.pgpass)
termios service add postgresql -- su postgres -s /bin/sh -c \
  'exec postgres -D /var/lib/postgresql/data -c listen_addresses=127.0.0.1 -k /tmp'
termios service start postgresql
psql -h /tmp -U postgres -c 'select 1'         # the Unix socket, no password
psql -h 127.0.0.1 -U postgres -c 'select 1'    # TCP, the password from ~/.pgpass
termios service stop postgresql
```

`initdb` creates the database cluster once, in `/var/lib/postgresql/data`,
owned by the `postgres` user; the server runs as that user, listens on
127.0.0.1, port 5432, and puts its Unix socket in `/tmp`. The first `su`
line writes a random password for the database user `postgres` to
`/var/lib/postgresql/password` (mode 600), which `initdb` reads.

Programs in the guest connect through the Unix socket without a password
(`--auth-local=trust`). A connection over TCP needs the password
(`--auth-host=scram-sha-256`), which `psql` and other libpq programs read from
`~/.pgpass` (mode 600, one `host:port:database:user:password` line) without
asking.

The server's log is the service's log, `~/.termios/services/postgresql/log`.
`termios service stop` sends `SIGTERM`, which PostgreSQL takes as a smart
shutdown that waits for open connections to end, and `SIGKILL` after the
stop timeout (30 s). With long-lived connections, `--stop-timeout` gives the
shutdown more time.

## In the Termios guest

The workflow `.github/workflows/job-spool-tests.yml` runs the tests natively
and inside the guest, under the interpreter, with the command-line build on
GitHub's `ubuntu-24.04-arm` runners and the pinned Alpine 3.24.2 minirootfs.
`tools/guest/tests/probe_platform.py` reports how the emulated kernel behaves
for each facility the daemon uses, and `tools/guest/tests/measure_idle.sh`
measures the idle cost.

| Measurement in the guest | Result |
|---|---|
| `apk add python3` | 16 s, 51 MiB with dependencies |
| `termios job --version`, `add`, `list` | 2 to 3 s each |
| `termios jobd --once` with one job | 4 s |
| Host CPU time of the emulator over 120 s with the daemon idle (start-up excluded) | 0.01 to 0.02 s with the default settings (FIFO wake, 30 s safety poll); 0.05 s when polling every 5 s or with one hourly schedule; 0.00 s for an idle guest without the daemon |

The emulated kernel differs from Linux in these points, and the spool handles
each:

| Difference | Effect and handling |
|---|---|
| Field 22 of `/proc/PID/stat` (process start time) is 0 for every process, and process IDs start again from 1 at each app launch. | A leftover process group is killed only when the job's owner record has the current launch ID. Within a launch, the daemon first compares the command line, or checks that the process still leads its own session and process group and has been reparented to init. |
| `RLIMIT_FSIZE` and `RLIMIT_CPU` are accepted and not enforced; `RLIMIT_NOFILE` is. | The job fields `limits.fsize` and `limits.cpu` have no effect in the guest; timeouts still apply. |

## Examples

### Nightly repository sync

```sh
termios job schedule add nightly-sync --cron '0 3 * * *' --timeout 30m \
  --retry 2 --retry-delay 10m --notify failure --class net \
  -- git -C /root/src/app pull --ff-only
```

If the phone spends the night with Termios suspended, the 03:00 slot is
missed; the run happens once when Termios is next opened, and the result
records how long the guest was frozen.

### Run the tests when the phone is on the charger

The guest side is a schedule with a condition:

```sh
cat > /root/bin/on-charger.sh <<'SH'
termios info | grep -Eq '"battery_state": *"(charging|full)"'
SH
termios job schedule add charger-tests --every 6h --catch-up once \
  --condition-script /root/bin/on-charger.sh --condition-recheck 15m \
  --notify always --timeout 1h --cwd /root/src/app -- make test
```

The phone side is a Shortcuts personal automation: When *Charger* is
*Connected*, *Open App* Termios, with *Run Immediately*. Opening the app
resumes the guest; the daemon sees the suspension, runs the missed slot once,
and the condition confirms that the phone is charging. The job wraps itself in
`termios-busy` when that command exists, so the app stays awake while the tests
run.

### A long build with a notification

```sh
id=$(termios job add --label "release build" --notify always --timeout 3h \
       --cwd /root/src/app -- make -j2 release)
termios job logs "$id" -f
termios job wait "$id" && echo built
```

The build continues when the terminal is closed. A notification arrives when
the build finishes or fails, with the running time, excluding the time the app was
suspended.
