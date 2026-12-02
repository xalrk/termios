# Session journal

iOS can end Termios at any moment: memory pressure, a long suspension or a swipe in the app switcher all end every guest process without warning. The session journal records what each shell was doing, so that after such an end the next shell can say which command was cut off, where it ran and for how long, and can start it again.

It has two parts in `tools/session-journal/`:

| File | Role |
|---|---|
| `journal.sh` | Shell integration for BusyBox `ash`, `bash` and `zsh`. Sourced from the shell's start-up file; writes one or two records per command. |
| `termios journal` | The command: start and end markers, the report after a cut-off session, resume helpers, export and rotation. POSIX `sh` and `awk`; BusyBox is enough. |

Neither needs Python or any package beyond the shell itself.

## Install

Copy both files into the guest and source the hooks at the end of the shell's start-up file:

```sh
install -m 755 termios-journal /usr/local/bin/termios-journal
install -d /usr/local/share/termios
install -m 644 journal.sh /usr/local/share/termios/journal.sh
```

| Shell | Start-up file | Line to add at the end |
|---|---|---|
| BusyBox `ash` (the Alpine default) | `~/.profile` sets `ENV=$HOME/.shrc`; then in `~/.shrc` | `. /usr/local/share/termios/journal.sh` |
| `bash` | `~/.bashrc` | `. /usr/local/share/termios/journal.sh` |
| `zsh` | `~/.zshrc` | `. /usr/local/share/termios/journal.sh` |

The hooks act only in interactive shells. `TERMIOS_JOURNAL=off` in the environment turns them off for one shell.

## What is recorded

The journal lives in `${XDG_STATE_HOME:-~/.local/state}/termios/journal/` (override with `TERMIOS_JOURNAL_DIR`). The directory has mode 0700 and every file in it 0600.

For each session: when it started, the shell, its process ID, terminal and starting directory, and how it ended (`exit`, `hangup`, `terminated`, or cut off). For each top-level command: the command line, the working directory, the start time, the exit status and the duration.

Command output is never recorded. Nothing is recorded for commands run inside scripts or functions; only lines typed at the prompt.

### Privacy

- A command line that starts with a space is recorded as `(private)`: its time, directory and status are kept, its text is not. In `bash`, a line that `HISTCONTROL` keeps out of the history (`ignorespace`, `ignoredups`) is recorded as `(not in the shell history)`.
- Words that look like secrets are replaced by `<redacted>` before anything is written:
  - the value after `--password`, `--passwd`, `--pass`, `--token`, `--secret`, `--api-key`, `--apikey`, `--access-token`, `--auth-token`, `--client-secret`, `--private-key`, `-u`, `--user`, `Bearer`, `Basic`, `Token` and an `Authorization:` header;
  - the value of `NAME=value` when `NAME` contains `pass`, `token`, `secret`, `key`, `auth` or `cred` (any case), which covers `--password=…`, `GITHUB_TOKEN=…` and `?api_key=…` in URLs;
  - the password in `scheme://user:password@host`;
  - words that start like common credentials: `ghp_`, `gho_`, `ghu_`, `ghs_`, `ghr_`, `github_pat_`, `glpat-`, `xoxb-` and the other Slack prefixes, `sk-`, `AKIA` followed by 16 characters, `AIza`, and three-part tokens that start with `eyJ`;
  - everything after `-----BEGIN`.
- `TERMIOS_JOURNAL_REDACT` adds glob patterns, separated by spaces, of further words to replace (for example `'*@corp.example' 'acct-*'`).

A line that had something redacted is stored with its words joined by single spaces. The check runs in the shell before the record is written, so the secret never reaches the file. Patterns cannot recognise every secret; a leading space is the reliable way to keep a line out.

### Record format

`journal.log` is a text file with one tab-separated record per line. Fields are escaped: `\\`, `\t`, `\n` and `\r`.

| Record | Fields after the type |
|---|---|
| `S` session start | session ID, time, boot marker, process ID, shell, terminal, directory, uptime |
| `B` command began (`bash`, `zsh`) | session ID, time, number, directory, command |
| `E` command ended (`bash`, `zsh`) | session ID, time, number, exit status, duration in seconds |
| `C` prompt after a command (`ash`) | session ID, `u` + uptime, exit status, directory, command, history-file-changed flag |
| `X` session end | session ID, time, reason |
| `R` cut-off session reported | session ID, time |

Times are seconds since the epoch, with microseconds in `bash` and `zsh`. A session ID is `PID-STARTTIME`.

Each record is written with one `printf` to a file opened for appending, so concurrent shells do not interleave within a line. A record reaches the host's page cache as soon as it is written, which survives the app being killed; the shells do not call `fsync` per command. `termios journal` calls BusyBox `fsync` on the log at session start, session end and rotation, so a power loss or a kernel panic of the host can lose at most the records since the last of those.

### Rotation

When `journal.log` exceeds `TERMIOS_JOURNAL_MAX_BYTES` (default 262144), it becomes `journal.log.1`, the older files shift up, and the oldest beyond `TERMIOS_JOURNAL_FILES` (default 5) is deleted: a ring of at most six files, about 1.5 MiB. The check runs at every session start and, in the background, at about one prompt in 256.

## After a cut-off session

Each session leaves a marker file in `sessions/`. A clean exit removes it. When a shell starts, `termios journal start` checks the markers of other sessions: one whose process is gone (or whose process ID now belongs to a different process, or to another launch of the guest) ended without its exit hook. For each such session the new shell prints a report once:

```text
termios journal: session 812-1764537600 (bash) ended without exiting.
  started 2026-11-30 21:00:00; last activity 2026-11-30 21:03:12 (41m10s ago)
  running: make -j2 check
    in /root/src/project, since 2026-11-30 21:03:12, at least 0s
  the app was suspended 1 time (12m34s in total) after that point
  the app reported its previous run ended: memory limit (inferred)
  to resume: termios journal resume 812-1764537600
```

The suspension count and the reason come from the app's files, `/run/termios/gaps.log` and `/run/termios/last-exit.json`, when they exist (`TERMIOS_GAPS_FILE` and `TERMIOS_LAST_EXIT_FILE` override the paths). "Last activity" is the last record the session wrote, so the command ran at least until then; the journal cannot know when the app was killed.

## Commands

| Command | Effect |
|---|---|
| `termios journal report [SESSION...]` | Reports sessions that ended without exiting and have not been reported, or the sessions given. |
| `termios journal sessions` | Lists sessions with shell, start, length, command count and how they ended. |
| `termios journal show [SESSION]` | The commands of a session (default: the newest), with time, duration, status and directory. |
| `termios journal resume [SESSION]` | Prints the command the session was running when it was cut off, with a `cd` into its directory. |
| `termios journal resume [SESSION] --run` | Runs it, through `$SHELL -c`, in that directory. |
| `termios journal resume --attach` | Reattaches a `tmux` or `screen` session if one is still running. |
| `termios journal export [--session ID] [--since EPOCH]` | JSON lines for programs (below). |
| `termios journal status` | Location, size, live sessions and unreported cut-off ones. |
| `termios journal rotate [--if-needed]` | Rotates now, or only when the log is over the limit. |
| `termios journal project init [DIR]` | Creates `DIR/.termios-journal/`: commands run in `DIR` or below are also recorded in `DIR/.termios-journal/journal.log`. |

### Resuming

`resume` rewrites interrupted transfers so they continue instead of starting over:

| Command | Change |
|---|---|
| `curl … -o FILE` or `-O` | adds `-C -` |
| `wget …` | adds `-c` |
| `rsync …` | adds `--partial --append-verify` |

Other commands are repeated as they were. A command whose text was private or redacted cannot be resumed this way. Re-running is safe only for commands that tolerate it; `resume` prints the command first, and `--run` is a separate step. Shell functions and aliases of the original session are not available to `--run`, which starts a fresh `$SHELL -c`.

A `tmux` or `screen` server is itself a guest process, so it ends with the app; `--attach` helps only when the terminal closed and the server survived.

### Export format

`termios journal export` prints one JSON object per line:

```json
{"type":"session","session":"812-1764537600","shell":"bash","pid":812,"start":1764537600,"end":null,"end_reason":"cut-off","last_activity":1764537792.5,"cwd":"/root","tty":"/dev/pts/0","commands":14}
{"type":"command","session":"812-1764537600","n":14,"start":1764537792.5,"end":null,"duration":null,"status":null,"cwd":"/root/src/project","command":"make -j2 check","start_is_prompt_time":false}
```

`end_reason` is the reason given at exit, `"cut-off"` for a reported session that ended without exiting, or `null` while the session runs or before the report. A command with `"end": null` was running when the session ended. `start_is_prompt_time` is true for `ash`, where the start is the time the previous prompt appeared.

## How the shells are hooked

| Shell | Start of a command | End of a command | Clock | Processes started per prompt |
|---|---|---|---|---|
| `bash` | first `DEBUG` trap after a prompt; text from `history 1` | first command of `PROMPT_COMMAND` | `$EPOCHREALTIME` | none in bash 5.3 (`${ history 1; }`); none in older versions either (the history line goes through a file in the journal directory) |
| `zsh` | `preexec` hook | `precmd` hook | `$EPOCHREALTIME` (`zsh/datetime`) | none |
| BusyBox `ash` | none: ash has no hook before a command | a command substitution at the start of `PS1` | `/proc/uptime`, converted with the session's start record | one fork for the prompt; with `TERMIOS_JOURNAL_ASH_TEXT=tail`, also one `tail` of the history file |

`bash` keeps an existing `PROMPT_COMMAND` (the hook is put in front of it). If a `DEBUG` trap or an `EXIT` trap is already set, the journal's replaces the `DEBUG` trap and leaves the `EXIT` trap alone. `zsh` uses `add-zsh-hook` and leaves other hooks in place. In `ash` the hook prepends itself to `PS1`, so the line that sources `journal.sh` must come after any `PS1` assignment.

### Limits of the ash integration

- The start time of an `ash` command is the time of the previous prompt, so its duration includes the time spent typing it.
- By default `ash` records keep time, directory and status, and the text is `(command text not recorded)`: reading the text costs a `tail` process per prompt, about 4 ms under the interpreter (see [Cost per prompt](#cost-per-prompt)), above the budget. The report after a cut-off session still names the running command, from the last line of `$HISTFILE` (default `~/.ash_history`), which BusyBox writes before it runs each line.
- `TERMIOS_JOURNAL_ASH_TEXT=tail` records the text of each command from that last line. Concurrent `ash` sessions share the history file, so a line typed in one can be attributed to another. A command repeated verbatim within the same second as the prompt that preceded it, with the same status and directory, is counted once: the history file's time has a resolution of one second.
- The time comes from `/proc/uptime`, which the Termios guest reports to the hundredth of a second, as Linux does. Older builds of the emulator never reported a `/proc` descriptor ready to `poll`, so BusyBox's `read` of a `/proc` file blocked for good; the current one does (run 46805770479). `termios journal start` still checks this with a one-second test, and `ash` records carry no time where the read blocks. `termios journal` itself reads `/proc` with `awk`.
- A BusyBox built without history saving (Ubuntu's, for example) writes no history file; then no text is available in either mode.
- Without command text, consecutive commands with the same status and directory and no new history line are counted as one. Users who need every command recorded use `bash` or `zsh`.

## Cost per prompt

The integration must cost a few milliseconds per prompt at most under the interpreter. The table records the measurement of `tools/session-journal/tests/test_journal.py`, which sends 60 empty commands to an interactive shell on a pseudo-terminal, with and without the journal, and takes the best of three runs.

| Shell | Host | Without journal (ms per prompt) | With journal | Added |
|---|---|---|---|---|
| _filled in from the CI run_ | | | | |

## Tests

```sh
cd tools/session-journal/tests
python3 -m unittest -v test_journal
```

The tests start real interactive shells on a pseudo-terminal: recording, exit statuses, durations, redaction of the secrets listed above, private lines, file modes, a shell killed in the middle of `sleep 300` together with a fake suspension and exit reason from the app, the report in the next session, `resume`, rotation into a ring of files, per-project journals and the cost per prompt. `TJ_ASH` names the BusyBox shell (`busybox sh` on Ubuntu), `TJ_REPORT` a Markdown file for the measurements. The workflow `.github/workflows/snapshot-tests.yml` runs them on `ubuntu-latest` and inside the Termios guest (the `journal` and `repeat` steps) on every push; see [Snapshots](SNAPSHOTS.md#tests) for the guest runner. The cost per prompt is wall-clock time, so the 5 ms limit (`TJ_MAX_OVERHEAD_MS`) applies to the native job; in the guest, under the interpreter on a shared runner, it is measured and reported against a limit of 40 ms.
