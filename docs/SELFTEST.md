# Self-test

`termios selftest` (also `termios doctor`) checks what works on the device it
runs on and writes one report. It is meant for the first session on a new
phone or a new build: run it, send the report back, and compare reports
between builds with `diff`.

```sh
termios selftest                    # every check that needs no person, about two minutes
termios selftest --interactive      # the guided checks that need a person
termios selftest --resume           # continue the latest run where it stopped
termios doctor terminal             # the terminal's layout: views, keyboard, grid and scroll position, in points
```

| Option | Effect |
|---|---|
| `--interactive` | Walk through the checks that need a person, one at a time, adding the answers to the latest report (or starting one). |
| `--resume` | Continue the latest run, skipping every check it already recorded. Combine with `--interactive` to continue the guided part. |
| `--no-memory` | Leave out the two memory ceiling measurements at the end. |
| `--quick` | Leave out the memory measurements and the benchmarks. |

## How it runs

The self-test is a shell script that Termios installs at
`/usr/local/share/termios/selftest.sh` and rewrites at startup. The app's
`termios` command hands `selftest` and `doctor` to this script through the small
dispatcher script at `/usr/local/bin/termios`, so the self-test runs as an
ordinary guest program and uses the other subcommands like any script would.

Each check runs in its own process with a time limit. A check that hangs is
stopped and recorded as failed (`timed out after N s`), and the next one runs.
Before a check starts, an entry saying it did not finish is recorded, so if a
check stops the whole app, the report says which one. `--resume` then carries
on after that check instead of running it again. Ctrl-C writes the report for what has
run so far.

The run's working files are kept in `~/.termios-selftest/`: `RUN.jsonl` and
`RUN.tsv` hold the records, `RUN.facts.json` the output of `termios facts`,
`RUN.probe-MODE.jsonl` the native probe's lines, and `RUN.work/` scratch
files. `latest` names the run `--resume` and `--interactive` continue.

## Report

The report is two files in the home directory, rewritten whenever a run
finishes or is interrupted:

- `~/termios-selftest-RUN.txt`: a header (device, iOS, app), the summary, one
  line per check, and the native probe's lines per mode;
- `~/termios-selftest-RUN.json`: the same as data.

`RUN` is the start time, `YYYYMMDD-HHMMSS`. The JSON format is
`termios-selftest/1`:

```json
{"format":"termios-selftest/1","run":"20261201-101500","generated":"2026-12-01T10:17:42Z",
 "summary":{"PASS":70,"FAIL":2,"WARN":0,"SKIP":4,"INFO":22},
 "facts":{...},
 "checks":[
{"id":"app.version","status":"PASS","seconds":0.3,"detail":"exit 0, output has Termios"},
{"id":"probe.default","status":"PASS","seconds":4.1,"detail":"exit 7, 61 lines, 3 calls failed","data":[{"check":"...","result":"..."}]}
]}
```

- `facts` is the output of `termios facts` (below), or `null`.
- Each check has a stable `id`, one `status`, the `seconds` it took, and a
  one-line `detail`; probe checks add `data`, the probe's lines in order.
  Checks keep the order in which they first ran; a check run again (for
  example by a second `--interactive`) keeps its place and shows the newest
  result.
- The JSON report has one check per line, so `diff` between two reports shows
  changed checks directly. Seconds and the benchmark details differ between
  any two runs; compare ids and statuses first.

| Status | Meaning |
|---|---|
| `PASS` | The check did what it should. |
| `FAIL` | The check did not do what it should, timed out, or did not finish. |
| `WARN` | A failure that does not mean Termios is broken, such as no network. |
| `SKIP` | Not applicable or not possible here; the detail says why. |
| `INFO` | A measurement or fact, not a verdict. |

A new format version is used only when existing fields change meaning; new
checks and new fields can appear within `termios-selftest/1`.

## Checks without a person

| Ids | What |
|---|---|
| `app.*` | `termios facts` works; device model, iOS, app version, and bundle identifier as installed. |
| `signature.*` | A code signature is present; team identifier; the app group is entitled and its container resolves (skipped in the simulator when the group is missing there); the increased-memory-limit and extended-virtual-addressing entitlements; `get-task-allow`; keychain access groups; the expiry date of the provisioning profile, after which a sideloaded build stops opening (skipped without a profile, as in the simulator). |
| `memory.now` | Available memory, footprint, and the limit they imply. |
| `state.*` | `/dev/stdin`, `/dev/stdout`, `/dev/stderr`, `/dev/fd`, and `/dev/shm` exist and work; data protection of the root filesystems and their databases (complete protection would make them unreadable while the phone is locked); debugger attached; thermal state and low-power mode; notification and location authorisation (read only, no prompt); the background download session identifier; keep-alive status. |
| `commands.*` | `termios help` keeps the two-space format; an alias; an unknown subcommand; `info`, `network`, `audio`, `voices`, `brightness` (read), `sensor` (without `-p`; it asks for the `sensor` permission once per session, a warning when not allowed, skipped in the simulator, which has no motion sensors); `info` lists `features`; `termios dev status` says developer mode is off and its other actions exit 1 and change no file ([developer mode](DEVELOPER_MODE.md)); a clipboard round trip through `/dev/clipboard` and `termios clipboard` when the clipboard is empty. |
| `policy.*` | Usage errors and refusals that must happen before any UI: URLs `termios open` refuses, bad options and missing files, and `NO_OFFLOAD=1` reaching the placeholder. |
| `compat.*` | The Termux compatibility commands are installed, and their harmless paths work: `termux-info`, `termux-battery-status` (skipped in the simulator, which reports no battery), `termux-tts-engines`, `termux-dialog -l`, `termux-sensor -l`, `termux-reload-settings`, `pkg help`, an impossible command (`termux-sms-send` exits 1), and a usage error. |
| `io.*` | Output is byte-identical through a pipe and a file; a command writes to the terminal and runs with `/dev/null` as stdin; SIGTERM stops a running command at once. |
| `probe.*` | With `Termios-probe.ipa` only: the probe's default run, `--return`, `--exit`, and `--symbols` with their exit statuses and every line as data; stdin through a pipe and from `/dev/null`; SIGTERM ending a sleeping native program with status 143. |
| `web.*` | `termios serve` serves a test page; a headless `termios web` session opens it, reads, queries, fills, clicks, waits, collects console output, writes a snapshot that must be a PNG, navigates to a second loopback page, reports a missing element, and closes; a public page cannot send its own tab to the loopback page; `termios preview` evaluates a script and saves a snapshot. |
| `net.*` | DNS and HTTPS to `example.com` (warnings only). |
| `bench.*` | An emulated CPU loop, the probe's native CPU loop with thermal and low-power samples, 32 MiB written with fsync and read back, and 500 small files. |
| `fs.*` | Rename over an existing file, hard links, relative symlinks, sparse files, fsync, inotify (through `inotifyd` when present), and case sensitivity. |
| `memory.ceiling-*` | With the probe: how far anonymous and file-backed allocations get before less than 96 MiB would remain. These run last, after the report has been written once. |

The clipboard check never reads text another app put there (that would show
the paste prompt): with text on the clipboard it is skipped and done by
`--interactive`, and with images or other content it is skipped.

## Guided checks

`--interactive` asks each question in a native dialog with Yes, No, and Skip;
the answers become `PASS`, `FAIL`, and `SKIP` under `ask.*`. The steps are a dialog;
notification permission and a banner; the share sheet and open-in sheet
(close them); the photo picker, camera, contacts picker, and document scanner
(pick or cancel); speech; haptics; the torch; Face ID, Touch ID, or passcode; a
Shortcuts round trip; Safari and back; the web preview of a local page and its
snapshot; the clipboard when it holds text (tap Allow Paste); keep-alive while
the phone is locked; and, when attached, a hardware keyboard and the key bar.
At the end it offers to share the report through the share sheet.

The Shortcuts step needs a shortcut named `Termios Self-Test`: in the Shortcuts
app tap +, add the action Text containing `ok`, then the action Stop and Output
with that text, and save it under that name. Without one, answer "Not now" and
the step is skipped.

The keep-alive step switches `termios keepalive on`, writes a heartbeat every
second for 90 seconds, and asks you to lock the phone for about a minute. It
passes when no gap between heartbeats exceeds 5 seconds. With the probe, the
step also runs `native-probe --locked-io` alongside to see whether files can be
written while the phone is locked.

## termios facts

```sh
termios facts
```

Prints, as one JSON object, what the app knows about itself: `device` (model
identifier, iOS version, processors, whether it is the simulator), `app` (bundle identifier, version,
build), `signature` (whether there is a code signature, team identifier,
application identifier, `get-task-allow`, app groups, keychain access groups,
the two memory entitlements, every entitlement, and `entitlements_source`:
`signature`, or `executable section` in the simulator, which keeps them in the
executable's `__entitlements` section, and `profile_expires`: the expiry date
of the provisioning profile in ISO 8601 UTC, or `null` without a profile or
when its date cannot be read),
`app_group_container`, `data_protection`, `memory` (physical, available,
footprint, the limit they imply, and, when the system reports it, the bytes left
under the limit), `debugger_attached`, `thermal_state`, `low_power_mode`,
`notifications` and `location` authorisation, `keepalive`,
`background_sessions`, `clipboard` (whether it holds text and how many items,
read without the paste prompt), and `commands` (the subcommand versions).
`termios facts` shows no prompt and changes nothing.

## In the iOS simulator

`.github/workflows/sim-tests.yml` runs the app in the iOS simulator on a
macOS runner. Two hooks let it drive the app without a person:

- **The launch command for one launch.** The workflow passes `-Init Command`
  with a command array as a launch argument. This argument lands in the
  `NSUserDefaults` argument domain, so the first terminal session runs
  [`tests/sim/launch-checks.sh`](../tests/sim/launch-checks.sh) instead of the
  login shell, and nothing is saved to the settings. The script writes
  `/root/.termios-launch-check` at once, which tells the workflow that the
  shell started, records a few terminal checks in
  `/root/.termios-launch-results.txt`, and then starts the usual login shell.

  The command array, with its arguments, must fit in 4096 bytes, as any
  launch command must. A longer one is never run shortened: the app
  shows "could not start session" instead, so a longer script goes in a file
  that the command runs.
- **Self-test mode** (`app/SelfTest.m`). This mode exists only in simulator builds,
  and in device builds made with the preprocessor setting
  `TERMIOS_DEVICE_SELF_TEST` defined, which no configuration in the project
  defines (for such a build pass
  `GCC_PREPROCESSOR_DEFINITIONS='$(inherited) TERMIOS_DEVICE_SELF_TEST=1'`
  to `xcodebuild`). Every other build ignores the argument; the guest command
  `termios selftest` is separate and works in every build.

  The mode does nothing unless the app is launched with the argument `--termios-self-test`
  and the app's data container holds `Library/SelfTest/script.sh`; a launch
  from the home screen passes no arguments. `Library/SelfTest` is never
  mounted in the guest (`Documents` is, at `/mnt/Termios`), so a guest
  program can neither plant the script there nor read the results. For that
  launch the app copies the script to `/var/tmp/termios-selftest` in the
  guest, with any files from `Library/SelfTest/files` in its `files`
  directory, and the terminal session runs it before the login shell.

  Nobody answers permission prompts in such a run, so until the script
  finishes, the broker (the part of the app that decides on permissions) holds
  the session grants that "Allow All Programs for
  Now" would give for `clipboard.read`, `sensor`, and `download` from
  `127.0.0.1` (levels, allow-lists, and safe mode still apply, and every other
  capability asks as usual). Each grant is logged, appears in the activity
  list, and is listed in `started` and in the first line of the script's
  output.

  A guest program cannot start this mode: it needs the launch
  argument, which only development tools such as `simctl` pass. While the mode
  runs, another guest program can still use the grants until the script
  finishes (they belong to the app's one session), change the
  script's copy, output, and status in `/var/tmp/termios-selftest`, ask
  for screenshots, which the app writes only to `Library/SelfTest`, and
  have the app queue job-spool jobs (below), which can only name templates
  defined in the guest.

  The results are copied back to `Library/SelfTest`:

| File | Contents |
|---|---|
| `started` | The boot status, the host path of the guest directory, and the session grants. |
| `output.txt` | The script's combined output. |
| `status` | The script's exit status. |
| `done` | Written last: `status N`, or `error ...` when the script could not run. |
| `screens/NAME.png` | The app's windows, captured when the script creates the file `shots/NAME` in the guest directory. |

For each file `jobs/NAME` that the script creates in the guest directory,
holding `checked TEMPLATE` or `unchecked TEMPLATE`, the app queues a job the
way the Shortcuts action Queue Job does ([Shortcuts](SHORTCUTS.md#queue-job))
and answers in `jobs/NAME.result` with `queued ID running`, `queued ID
waiting`, or `error MESSAGE`. `checked` goes through the `shortcuts.jobs`
permission, which this mode leaves as it is (off), so it tests the refusal;
`unchecked` skips that check and the locked-phone check, and tests the
writing of the job.

For each file `app/NAME` that the script creates in the guest directory, the
app does one thing on its own side and answers in `app/NAME.result`:

| NAME | What the app does | Answer |
|---|---|---|
| `inbox-hook-off`, `inbox-hook-on` | Turns **Run the Inbox Hook** off or on for this launch only (the argument domain, so the saved setting is unchanged) and imports `selftest-NAME.txt` into `~/Inbox` as a file sent from another app. | `importing FILE hook on` or `off`; the script then watches `~/Inbox` and its hook. |
| `quick-actions` | Reads the Home Screen quick actions the app set. | Their types, separated by spaces. |
| `font-broken` | Imports a file that is not a font as **Import Font…** does. | `refused deleted unlisted: MESSAGE` when it is refused, its copy deleted, and the font list unchanged. |

With `--termios-self-test-exit-after SECONDS` the app exits that many
seconds after writing `done`. The workflow uses this mode to run
[`tests/sim/selftest.sh`](../tests/sim/selftest.sh), for which it embeds
`NativeProbe.framework` and ripgrep as `Rg.framework`. Each check prints one
`CHECK` line, `PASS`, `FAIL`, `WARN`, `SKIP`, or `INFO`, in these stages:

| Stage | What it checks |
|---|---|
| `boot` | The guest boots and a shell runs, with a terminal. |
| `fs` | Files, pipes, and processes. |
| `net` | The network from the guest, and memory past the end of a mapped file; network results only warn. |
| `cmd` | The guest commands, among them the clipboard, the new dialog kinds, `termios media`, `termios midi` with the loopback pair, and `termios preview`. |
| `suite` | `tests/guest-commands/run.sh`, the command checks kept with the commands. |
| `probe` | The native program `NativeProbe.framework`. |
| `rg` | Native `rg` against the guest's own `rg`: output, interruptions, three at once, and pipelines. |
| `doctor` | `termios selftest --quick`, the app's own self-test. |
| `cancel` | A cancelled native program: the next run waits for it to end. |
| `waits` | Sleeps, signals, timeouts, CPU time, and exits, which the kernel runs through the host's own wait and clock calls: `sleep infinity` keeps sleeping, a signal ends a sleeping program, a read on an empty pipe and a program with several threads within a second or two, `timeout` returns in time, a busy second shows as CPU time, and nothing is left behind. A result outside its bound is a warning. |
| `web` | The web driver, secrets, downloads, and installs, against a page served in the guest. |
| `termux` | `termios toast` while the app is in front, the refusals of the additions for Termux:API that are off by default (`camera --capture`, `contacts --all`, `sms`), `record --status`, and `sensor --steps`. |
| `jit` | `termios jit-exec` is registered and off until the user turns it on. |
| `dev` | Developer mode is off in a self-test launch and `termios dev` changes nothing. |
| `listen` | Servers listen on this phone only while `net.listen` is off, the default. |
| `jobs` | The job spool tools from the overlay, and jobs queued as Queue Job queues them. |
| `sessions` | `termios sessions` lists the sessions, a kept program (marked with `termios keep waiting`, and its question) and a queued job, and still answers in time, as one JSON object, when one source hangs. |
| `app-extras` | The Inbox hook runs nothing while off and once, with the guest path as its one argument, while on; the quick actions are set; a broken font is refused and deleted. |
| `notify` | Notifications, whose permission cannot be granted from the command line: run after every check that needs the app in front, since the permission alert takes the app out of the front. A question nobody answers (`--ask --wait 3`, as `phone_ask` of `termios mcp` runs it) ends with exit 4 and no answer printed. Six busy jobs ended with `--notify` all end, and the notify rate refuses at least one of their notifications. A failure is a warning unless the permission was granted. |
| `last` | A check that ends the app if the argument limit does not hold. |

The workflow runs on pushes to `integration` that change the app or the
runtime, and from the Actions tab, where it can build another ref with its
own test scripts. A run that has started is left to finish when a newer push
arrives. The job fails when the build fails, when the shell does not start,
when the app is not running 15 seconds after the shell started, or when it
is not running 25 seconds after a relaunch that follows an out-of-range font
size. It also fails when a `CHECK FAIL` line appears, when the script does
not finish or exits with a status other than 0, or when a self-test step
(building the probe, preparing the run, the run itself) does not complete;
`WARN`, `SKIP`, and `INFO` lines do not fail it. The pass and fail counts and
the names of the failed checks go to the job summary. Setting
`SELFTEST_BLOCKING` at the top of `.github/workflows/sim-tests.yml` to
`'false'` turns these self-test failures into warnings.

## Testing the script

`.github/workflows/selftest-script.yml` runs `app/termios-selftest.sh` under
busybox `ash` in the official Alpine image (with Alpine's `busybox-extras`
for the stub's HTTP server), against stub
`termios` and `native-probe` commands (`tests/selftest-script/bin/`) that
answer like the real ones. `tests/selftest-script/run.sh` makes the stub
probe end the script in the middle of `probe.default`, as an app crash would,
then runs `--resume` and a guided `--interactive` run whose dialogs the stub
answers. `tests/selftest-script/check_report.py` validates the report: its
format, that the crashed check is recorded as unfinished and not run again,
and the expected result of every group. The workflow guards against shell-dialect
mistakes only; the real commands are exercised on a simulator or device.

Two environment variables exist for such runs: `TERMIOS_SELFTEST_CLIPBOARD`
names the clipboard device (default `/dev/clipboard`) and
`TERMIOS_SELFTEST_HEARTBEAT` the length of the keep-alive heartbeat in
seconds (default 90). `TERMIOS_SELFTEST_STATE`, `TERMIOS_SELFTEST_OUT`, and
`TERMIOS_SELFTEST_PORT` move the working files, the report, and the test
server's port.
