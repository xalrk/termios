# Remote execution

`termios remote` runs selected commands on a faster Linux or macOS machine over
SSH while the project files, the editor or agent session, and the terminal stay in
the Termios guest. The guest interprets AArch64 code without a JIT (just-in-time
compiler), so compilers, bundlers, and test runners are many times slower there
than on a laptop, home server, or cloud VM. When that machine answers,
`termios remote run -- make` mirrors the project to it, runs `make` there, and
copies the outputs back. If it does not answer, the same command runs locally.

The tool lives in [`tools/remote-run`](../tools/remote-run): a Python 3 client
(the `termios remote` launcher and `termios_remote.py`, standard library only)
and a POSIX sh helper (`remote-helper.sh`) that the client installs on the build
host.

## Requirements

| Side | Needs |
|---|---|
| Guest (phone) | Python 3.11 or newer, `openssh-client`, and `rsync`. Install with `apk add python3 openssh-client rsync`. No daemon and no root. |
| Build host | `sshd` with key login, POSIX `sh`, `awk`, `ps`, and rsync 3.x. Optional: `tmux` for attachable jobs, `docker` or `podman` for container builds. |

macOS ships an old or reduced `rsync`; install rsync 3 (for example with Homebrew)
and set `rsync_path` in the host entry. The login shell of the build host can be
sh, bash, zsh, fish, or csh: every command line the client sends uses only
`[A-Za-z0-9._/-]` and spaces.

## Install

Copy the three files into one directory and link the launcher onto `PATH`:

```sh
mkdir -p /usr/local/lib/termios-remote
cp tools/remote-run/termios-remote tools/remote-run/termios_remote.py \
  tools/remote-run/remote-helper.sh /usr/local/lib/termios-remote/
ln -sf /usr/local/lib/termios-remote/termios-remote /usr/local/bin/termios-remote
```

The launcher loads `termios_remote.py` and `remote-helper.sh` from the directory
of its resolved path. Keep that directory writable on the first run: the
launcher stores the compiled module in `__pycache__` there (Termios sets
`PYTHONDONTWRITEBYTECODE=1` for guest programs, so Python does not write it on
import), which saves about one second per start in the guest.

## Set up a build host

Key login must work without a prompt. Give the host a short alias in
`~/.ssh/config` (LAN address, Tailscale name, or similar):

```text
Host builder
    HostName 100.101.102.103
    User me
    IdentityFile ~/.ssh/id_ed25519
```

Then:

```sh
termios remote setup builder
```

`setup` connects with `BatchMode=yes`, so it never asks for or handles a
password. When key login or the host key is missing, it prints the exact
`ssh-keygen`, `ssh-copy-id`, and `ssh builder true` commands to run by hand, then
stops. On success it creates the base directory (`~/.termios-remote` by default)
and installs the helper. It records the remote operating system, architecture, C
library, core count, home directory, rsync version, `tmux`/`docker`/`podman`
availability, and whether `binfmt_misc` can run AArch64 binaries, measures the
command round trip, and writes the entry to `~/.config/termios-remote/hosts.toml`.
The first host becomes the default.

Options: `--name NAME`, `--port N`, `--user USER`, `--identity FILE`,
`--base DIR`, `--ssh-config FILE`, `--ssh-option OPT` (repeatable),
`--default`.

## Command reference

| Command | Effect |
|---|---|
| `run [OPTIONS] -- CMD [ARG...]` | Mirror the project, run `CMD` on the build host in the mirrored working directory, and copy outputs back. Runs locally when the host is unreachable. |
| `start [--name JOB] [--backend auto\|tmux\|nohup] [--notify ARG]... -- CMD...` | Mirror the project and start `CMD` as a job that survives the phone sleeping or disconnecting. |
| `attach JOB` | Attach to the job's tmux session (detach with the tmux prefix, then `d`), or follow its log when the job runs without tmux or has finished. |
| `logs [-f] JOB` | Print the job log; `-f` follows it until the job ends. |
| `stop [--remove] JOB` | Send SIGINT, then SIGTERM, then SIGKILL to the job's processes, ten seconds apart. |
| `wait JOB [--pull] [--back PATTERN]... [--notify-local CMD]` | Wait for the job to end and exit with its status; `--pull` copies outputs back. |
| `jobs` | List the project's jobs with their state. |
| `sync [--dry-run]` | Mirror the project now. |
| `pull [--back PATTERN]... [--dry-run]` | Copy remote changes back now (after a job, for example). |
| `setup DEST [OPTIONS]` | Add or refresh a build host. |
| `hosts [--default NAME] [--remove NAME]` | List hosts, change the default, or remove one. |
| `wrap [--dir DIR] NAME...` | Create shims for commands. |
| `unwrap [--dir DIR] [NAME...]` | Remove shims (all when no name is given). |
| `status` | Project root, host, reachability, last sync, and jobs. |
| `doctor` | Check local tools, PATH order, the connection, the remote helper, rsync, container runtime, and emulation. |
| `clean [--all]` | Delete the project's mirror on the build host (`--all`: every mirror this device created). |

`run` options:

| Option | Meaning |
|---|---|
| `--host NAME` | Build host; otherwise `$TERMIOS_REMOTE_HOST`, the policy file's `host`, then the default host. |
| `--sync auto\|always\|never` | `auto` (default) skips rsync when the local tree is unchanged since the last sync and the remote mirror is intact; `always` runs rsync; `never` uses the mirror as it is and copies nothing back. |
| `--back PATTERN` | Declared output; repeatable. Overrides `sync.back`. |
| `--back-max BYTES` | Copy-back limit per run (default 64 MiB). |
| `--back-report` | List what would be copied back without copying. |
| `--no-back` | Copy nothing back. |
| `--tty` | Allocate a remote terminal (interactive programs, colour, window size). |
| `--env NAME` | Forward one more environment variable; repeatable. |
| `--image IMAGE`, `--no-container` | Override the container setting for this run. |
| `--no-local-fallback` | Exit with status 125 instead of running locally when the host is unreachable. |
| `--dry-run` | Show the rsync plan and the remote command; run nothing. |
| `--timings` | Print per-phase timings to stderr. |
| `-q`, `--quiet` | Suppress the line that says where the command runs. |

Environment: `TERMIOS_REMOTE_QUIET=1` (same as `-q`), `TERMIOS_REMOTE_HOST`,
`TERMIOS_REMOTE_OFF=1` (shims run the local command), `TERMIOS_REMOTE_TTY=1`
(shims allocate a terminal), `TERMIOS_REMOTE_LOCAL_FALLBACK=0`,
`TERMIOS_REMOTE_TIMINGS=1`, and `TERMIOS_REMOTE_CONFIG`, `TERMIOS_REMOTE_STATE`,
`TERMIOS_REMOTE_SHIMS` for the configuration, state, and shim directories.

Exit status: the remote command's status; 128+N when it died from signal N;
125 for configuration errors and failed transfers; 255 when the connection
dropped during the command.

## Project policy

The project root is the nearest directory containing `.termios-remote.toml`,
otherwise the nearest Git top level. `/` and the home directory are refused as
roots. The policy file is optional; all keys are optional:

```toml
host = "builder"

# Commands that shims send to the build host. Empty: every wrapped command.
remote = ["make", "cargo", "npm"]
# Commands that shims always run locally.
local = ["git"]

[sync]
exclude = ["*.log", "/data/", "secrets.env"]   # never sent, never copied back
include = []                                    # re-include something ignored
gitignore = true      # honour .gitignore files (per directory)
git = false           # also mirror .git
back = ["build/app", "dist/**"]   # declared outputs
back_max_bytes = 67108864

[env]
forward = ["MY_BUILD_FLAG"]   # in addition to the default list
never = ["NODE_ENV"]

[paths]
"/opt/sdk" = "/home/me/sdk"   # rewrite argument prefixes for the build host

[container]
image = "registry.example/alpine-build:3.24"
runtime = "docker"            # or podman; default: whichever the host has
platform = "linux/arm64"
user = "host"                 # docker: run as the remote user's uid:gid

[jobs]
notify = ["curl", "-fsS", "-d", "build finished", "https://ntfy.example/topic"]
```

Patterns follow rsync filter syntax, which matches `.gitignore` for common
cases: a leading `/` anchors to the project root, a trailing `/` matches a
directory, `*` stays within one path component, and `**` crosses components.
`.termios-remote-ignore` files work like `.gitignore` files and apply even with
`gitignore = false`.

Host entries in `hosts.toml` accept `ssh`, `port`, `user`, `identity`,
`ssh_config`, `ssh_options` (list), `base`, `rsync_path`, `path_prepend` (list
of remote directories put first on `PATH`), `compress` (rsync `-z`, for slow
links), `connect_timeout` (seconds, default 4), `persist` (control connection
lifetime, default 600), `io_timeout` (rsync, default 120), `down_cache`
(seconds an unreachable result is remembered, default 20), `notify`, and a
`container` table. `ssh_options` refuses `StrictHostKeyChecking=no`,
`UserKnownHostsFile=/dev/null`, `ProxyCommand`, and `LocalCommand`; put those in
`~/.ssh/config` if they are really needed.

## How a run works

1. **Reach the host.** A shared OpenSSH control connection (`ControlMaster`,
   socket under `~/.local/state/termios-remote/cm`) carries every later step.
   The client checks the socket directly; when the connection was last used more
   than 30 seconds ago it also runs `true` over it, which catches a connection
   that died while the phone slept. A failed connection is remembered for 20
   seconds so a burst of shim calls does not wait on the timeout each time.
2. **Scan and mirror.** The client stats the project tree (skipping `.git` and
   directories that the policy or the root `.gitignore` exclude by plain name)
   and compares the result with what it sent last time. When nothing changed and
   the mirror is intact, rsync is skipped. Otherwise `rsync -rlpt --delete-after
   --delay-updates --partial-dir=.termios-remote-partial` copies the tree to
   `BASE/p/NAME-HASH/tree`, where the hash covers a random per-device id and the
   project path. Excluded paths are neither sent nor deleted, so build caches on
   the remote (`target/`, `node_modules/`, `build/`) survive. Each completed
   sync writes a generation token to `tree/.termios-remote-gen`; a skipped sync
   asks the helper to verify the token, and a missing or different token (the
   mirror was deleted or edited) triggers a full sync and a retry.
3. **Run.** The command line, working directory, environment, and container
   settings form a short sh script in which every value is single-quoted. This
   script is hex-encoded and passed as one argument to
   `/bin/sh BASE/lib/helper-ID.sh run`, so no part of it is ever parsed by the
   login shell. The helper decodes the script, changes to the mirrored
   directory, exports the forwarded variables, and runs the command with its
   arguments exactly as given. Standard input, output, and error pass through ssh unchanged.
4. **Copy back.** A dry-run rsync from the mirror lists every file that differs
   from the local tree, with size and modification time. A file counts as
   changed on the remote when it differs from what step 2 sent. It is copied
   back when it matches the declared outputs (or any path, when none are
   declared), the local copy has not changed since the sync, and the run stays
   under the size limit. Paths inside excluded directories come back only when a
   declared output names them, for example `--back target/release/app`.
   After the copy, executables are checked against the local platform.

## Conflicts and what is copied

The device is the source of truth for the project.

| Situation | Result |
|---|---|
| Remote created or changed a file, local copy untouched, file declared (or nothing declared) | Copied back. |
| Remote changed a file that was also edited locally during the run | Local version kept; reported as changed on both sides. |
| Remote changed a file outside the declared outputs | Reported, not copied. |
| Remote deleted a file | Reported, kept locally. |
| Copying would exceed the size limit | Remaining files reported, not copied. |
| Remote changed a file inside an excluded directory | Ignored (build caches). |

Whenever something was reported and not copied, the next run performs a full
sync, which restores the mirror to the local state (rsync `--delete` removes
remote-only files outside excluded paths).

## Environment, paths and platforms

Only variables on an allow-list reach the build host: common build settings
(`CC`, `CXX`, `CFLAGS`, `CXXFLAGS`, `CPPFLAGS`, `LDFLAGS`, `LDLIBS`, `MAKEFLAGS`,
`AR`, `LD`, `RANLIB`, `CPP`, `CMAKE_BUILD_TYPE`, `CMAKE_GENERATOR`, `GOFLAGS`,
`CGO_ENABLED`, `RUSTFLAGS`, `RUST_BACKTRACE`, `RUST_LOG`, `CARGO_TERM_COLOR`,
`NODE_ENV`, `PYTEST_ADDOPTS`, `PYTHONUNBUFFERED`, `PYTHONDONTWRITEBYTECODE`,
`CI`, `FORCE_COLOR`, `NO_COLOR`, `TZ`) plus `env.forward` and `--env`. Names
that look like credentials (`*TOKEN*`, `*SECRET*`, `*PASSW*`, `*AUTH*`,
`*API_KEY*`, `*_KEY`, `AWS_*`, `SSH_*`, `GH_*`, `GITHUB_*`, `NPM_*`, `DOCKER_*`,
and similar) are dropped unless listed by exact name. `PATH`, `HOME`, and locale
variables come from the build host. The remote command sees
`TERMIOS_REMOTE=1`. Nothing is written to disk on either side except the
project files, the request of a persistent job (its command line and forwarded
variables, in `BASE/p/.../meta/jobs/JOB/request`), and logs.

Arguments that are absolute paths inside the project, alone or after `--opt=`,
are rewritten to the mirror's path; `[paths]` adds more prefixes. Other
absolute paths that exist locally produce a warning, since the build host does
not have them. Compiler messages name the remote paths. In container mode the
project is mounted at its local absolute path (outside `/root`), so paths in
output match the device.

The build host can differ from the device in architecture, C library, and
operating system. `setup` records the host platform and prints a note when
binaries built there will not run in the guest (AArch64 Linux with musl).
After each copy-back, ELF and Mach-O executables are inspected and a warning
names any whose architecture, operating system, or dynamic C library differs
from the local one.

## Containers

With `container.image` set (policy, host entry, or `--image`), the helper runs
`docker run --rm -i --init` (or `podman run`) with the mirror bind-mounted at
the project's local absolute path (`container.mount` overrides it), the
mirrored working directory, forwarded
variables passed as `--env NAME`, `-t` in terminal mode, and for docker the
remote user's uid and gid so outputs stay writable. `/root` is private in most
images and shells resolve `cd` through it, so for a non-root container user a
project under `/root` (the guest's home directory) is mounted under
`/home/termios-remote` instead. The image pins the toolchain. An Alpine AArch64 image produces binaries that run in the guest:

```dockerfile
FROM alpine:3.24
RUN apk add --no-cache build-base
```

Build it on the host (`docker build -t alpine-build .`, adding
`--platform linux/arm64` on an x86-64 host) and set `image = "alpine-build"` and
`platform = "linux/arm64"`. On an x86-64 host this needs QEMU user emulation
registered in `binfmt_misc`. `setup` and `doctor` report whether an enabled
AArch64 handler exists; `termios remote` does not install or change it.

## Signals, terminals and exit status

Without `--tty`, the ssh process runs in its own session. Ctrl-C, SIGTERM,
SIGHUP, and SIGQUIT received by the client are sent to the remote command's
process tree through a second channel on the shared connection; a second
Ctrl-C sends SIGTERM and a third SIGKILL. The remote helper keeps running to
report the exit status, then the client copies outputs back and, when the
command died from the forwarded signal, ends itself with the same signal.
Typed input still reaches the command: when standard input is a terminal the
client relays it. If the ssh connection itself disappears, a watchdog in the
helper sends SIGHUP, then SIGTERM, then SIGKILL to the command.

With `--tty`, ssh allocates a remote terminal in raw mode; Ctrl-C reaches the
remote terminal as a byte, window size changes follow, and the remote
terminal's hangup stops the command if the connection drops. Standard output
and error are merged, as in any terminal.

## Wrappers

```sh
termios remote wrap make cmake ninja cargo go npm pnpm yarn pytest tsc gcc clang
export PATH="$HOME/.local/share/termios-remote/shims:$PATH"
```

Each shim is a short sh script. Inside a project with a configured host it
calls `termios remote shim NAME ARGS`, which applies the policy (`local`,
`remote`) and then behaves like `run`. Outside a project, with
`TERMIOS_REMOTE_OFF=1`, or inside a command that `termios remote` is already
running locally (`TERMIOS_REMOTE_DEPTH` is set), the shim runs the next `NAME`
on `PATH` directly, so a local fallback `make` does not send each `cc` it
starts to the build host. Scripts and agent programs that call `make` or `npm`
pick up the shims without changes. `unwrap` removes only files that carry the
shim marker.

Shims do not allocate a terminal unless `TERMIOS_REMOTE_TTY=1`, so programs keep
separate output and error streams. Commands that only read the project (`git`,
`ls`, editors) gain nothing from remote execution and belong in `local`.

## Persistent jobs

`start` mirrors the project and starts the command under `tmux` on the build
host (or `nohup` when tmux is missing or `--backend nohup` is given). The job
keeps running while the phone sleeps, loses the network, or closes the app.
Output goes to `BASE/p/.../meta/jobs/JOB/log`, the exit status to `status`.
`attach` joins the tmux session with a real terminal; `logs -f` follows the log
and ends with the job. When the job finishes, the notify command from
`jobs.notify` (policy), the host entry's `notify`, or `--notify` runs on the build
host with `TERMIOS_REMOTE_JOB`, `TERMIOS_REMOTE_STATUS`, and
`TERMIOS_REMOTE_PROJECT` set, so a push service can reach the phone while it is
asleep. `wait --notify-local CMD` runs a command on the device instead. Outputs
come back with `pull` or `wait --pull`, which apply the rules above.

A later `run` or `sync` updates the mirror under a running job; start long jobs
from a quiet tree or use a separate checkout.

## Concurrency, interruption and recovery

Each project has a lock file in the state directory. Syncing to the host takes
the lock exclusively, while running the command and copying its outputs back
take it shared. Several commands of one project can therefore run on the build
host at the same time, as they could locally, and a sync waits until every
running command's outputs are back (otherwise `--delete` could remove them from the mirror first).
A second lock serialises the copy-backs. State written by one run is reloaded
by the next lock holder.

An interrupted upload leaves completed files in place and partial files in
`.termios-remote-partial`; `--delay-updates` keeps the visible mirror
consistent, and the next run resumes the transfer. Because the state file is
only updated after a successful sync, an interrupted sync is always repeated.

Each remote command line starts with `test -r HELPER && exec ... || exit 199`,
so a missing helper is detected before anything runs; the client then reinstalls
it and retries the command. A stale mirror (generation mismatch, helper exit
status 254 with a mismatching token) is resynced and the command retried. Neither retry happens
after the command started. With piped input, the token is checked before the
command starts, since a retry cannot replay data already sent.

When the host stops answering between the reachability check and the upload,
the command runs locally (rsync exit status 12, 30, 35, or 255); once the command
has started remotely, a lost connection ends the run with status 255.

## Security model

- Commands run as the build host user; the build host must be trusted with the
  project's source and anything the build reads.
- Key login only, `BatchMode=yes`, host keys checked by the user's
  `known_hosts`. The client never disables host key checking and refuses host
  entries that try to.
- Arguments, file names, and environment values cross the connection as data
  inside a single-quoted script, decoded by the helper; the tests pass bytes
  1 to 255, quotes, newlines, leading dashes, globs, and `$(...)` through
  unchanged.
- Only the project root is mirrored. Symbolic links are copied as links and
  never followed, so a link to a file outside the project transfers no data;
  copy-back refuses links that point outside the tree (`--safe-links`) and
  rejects absolute or `..` paths.
- Environment variables are forwarded by allow-list; secrets stay on the device
  unless named explicitly.
- `.gitignore` excludes (for example `.env`) also keep files off the build host;
  add others to `sync.exclude` or `.termios-remote-ignore`.

## Measurements

GitHub-hosted runners, December 2026, build host on the same runner over
127.0.0.1 (no network latency; a LAN adds one round trip per phase).

| Case | Result |
|---|---|
| `run -- true`, 200-file project, nothing changed, native client (x86-64 / AArch64) | 88–109 ms / 93 ms median wall time, of which 44–58 ms in the tool's phases (ssh exec 12–23 ms, copy-back check 30–35 ms) |
| Same, client in the Termios guest | 1.6–1.7 s median wall time, of which 220 ms in the tool's phases; Python start-up (0.38 s) and module imports take the rest |
| Ctrl-C until the remote command is gone | 64–114 ms native, 217 ms in the guest |
| Unreachable host (connection refused), first and cached | 30–44 ms / 25–37 ms native, 1.46 s / 1.36 s in the guest |
| Plain `ssh host true` from the guest (new connection) | 1.29 s |

Lua 5.4.7, `make -j4 linux`, 4-core `ubuntu-24.04-arm` runner:

| Where | Seconds |
|---|---|
| Guest, local compile | 99.1 |
| Guest, `termios remote run`, first run (mirror upload, 37 files copied back) | 5.5 |
| Guest, `termios remote run` after changing one source file | 2.5 |
| Guest, `termios remote run` in an Alpine AArch64 container (musl binaries that run in the guest) | 6.7 |
| Runner, native `make` | 1.8 |

The first remote build is 18 times faster than the guest build. In the guest,
the fixed cost per invocation is dominated by starting Python and importing the
standard library modules the client uses, so batching work into one remote
command (`make` rather than many `cc` calls) matters more than the transfer.

## Guest notes

The guest job found these emulator behaviours; none blocks the tool.

- `poll()` on a guest descriptor backed by the host's `/dev/null` fails with
  `EPERM` (`poll: Operation not permitted` from ssh), because the host epoll
  backend refuses character devices without poll support. Linux reports
  `/dev/null` as ready. It only affects guests started with host `/dev/null` as
  standard input; the CI job feeds the guest a pipe.
- `rsync --version` and every rsync run print `missing syscall 464`
  (`getxattrat`); rsync falls back and works.
- Executing a file below an `ISH_BIND_MOUNTS` mount (host mode 0755) fails with
  `PermissionError: [Errno 13] Permission denied`; the same file copied into the
  fakefs runs. The bind mount is a host symlink inside the fakefs data
  directory, and files below it have no fakefs metadata.

## Other execution models

The mirror model above is implemented. Three alternatives cover cases it fits
poorly.

**Remote build caches.** Tools with content-addressed caches (sccache, ccache,
Turborepo, Nx, and Bazel remote execution) can point at a cache server on the build
host through an SSH tunnel (`ssh -L 8080:localhost:8080 builder`). Compilation
still happens in the guest, so this helps only when most results are cache hits
(CI and teammates already built the same inputs). Artefacts stay native to the
guest. `termios remote` does not manage tunnels; `ssh -fN -L` over the same
control connection works with these tools.

**Reverse mount.** The build host could mount or pull the project from the
phone (an SSH server in the guest, then `sshfs` or `rsync` from the host). This
avoids copying outputs back but needs inbound access to the phone, which mobile
networks and iOS background limits make unreliable, and builds over a network
file system pay a round trip for every `stat`. [Inbound access](INBOUND_ACCESS.md) is a
separate component; with it, a `reverse` backend could pull instead of push.

**Persistent sessions.** Long jobs that must outlive the phone's sleep are
implemented as `start`, `attach`, `logs`, `stop`, `wait`, and `jobs` above.

## Tests

`.github/workflows/remote-run-tests.yml` runs
[`tools/remote-run/tests/test_remote_run.py`](../tools/remote-run/tests/test_remote_run.py)
on `ubuntu-latest` (bash and fish login shells) and `ubuntu-24.04-arm`. Each
job starts a second sshd on 127.0.0.1:2222 for a separate user with a throwaway
key pair ([`start-sshd.sh`](../tools/remote-run/tests/start-sshd.sh)) and an
Alpine minirootfs imported into docker. The suite covers C, Python, and Node
round trips, exit status and signal propagation, terminal mode, binary-safe
standard streams, argument and file name quoting, copy-back rules and
conflicts, the policy file, path mapping, the unreachable-host fallback,
wrappers, concurrent runs, interrupted sync recovery, helper and mirror
recovery, container mode, persistent jobs with both backends, and the
diagnostics commands, and it measures the no-change overhead.

The guest job builds the Linux CLI, creates the Alpine fakefs from the
minirootfs pinned in `app/GuestARM64.xcconfig`, installs `openssh-client`,
`rsync`, and `python3` in the guest, and runs
[`guest-e2e.sh`](../tools/remote-run/tests/guest-e2e.sh): the client runs under
the interpreter against the runner's sshd, repeats a subset of the suite, and
compares a Lua 5.4.7 build in the guest with the same build sent through
`termios remote`, both directly and in an Alpine AArch64 container.

To run the suite locally against a throwaway sshd as the current user:

```sh
sh tools/remote-run/tests/start-sshd.sh /tmp/trr-sshd
TRR_SSH_CONFIG=/tmp/trr-sshd/ssh_config TRR_TEST_BASE=/tmp/trr-remote \
  python3 -m unittest -v tools/remote-run/tests/test_remote_run.py
```

## Limitations

- Remote compiler messages name remote paths outside container mode.
- A command killed with SIGKILL on the device leaves the remote command running
  until it ends or the control connection closes.
- Exit status 128+N cannot be told apart from a command that exited with that
  number, as in any shell.
- `.gitignore` negation (`!pattern`) is not applied by rsync; such files stay
  excluded unless listed in `sync.include`.
- Files that another tool edits on the build host outside a run are overwritten
  by the next full sync.
