# Guest setup

A new Termios installation starts in a bare Alpine Linux minirootfs (Alpine's
minimal root filesystem): BusyBox, `apk`, and little else. `termios setup`
turns it into a development machine: package repositories, a shell with a
prompt that fits a phone screen, Git, SSH, and profiles for language
toolchains and tools. The command is a POSIX shell script in
[`tools/setup/`](../tools/setup/) and needs only BusyBox and `apk` to start.

Which tools work under the emulator, how long they take, and how much memory
they use is recorded in [TOOL_COMPATIBILITY.md](TOOL_COMPATIBILITY.md), which
the `setup-tests` workflow generates.

## First steps

Termios installs `termios setup` in the guest: the script as
`/usr/local/bin/termios-setup`, and its profiles and checks under
`/usr/local/share/termios/setup/`. Until the base profile has been applied,
each login prints a one-line hint (from `/etc/profile.d/termios-setup.sh`).
On a new phone, run:

```sh
termios setup base
```

On a system set up on the first launch
([First launch](manual/getting-started.md#first-launch)), the profiles
chosen on the setup screen are applied for the new user in its first session
by `/usr/local/libexec/termios/login-as`, which Termios runs as `root` at the
start of each session before it logs the user in. Without a network
connection the choice is kept in `/var/lib/termios-login` and applied at the
next session start that has a connection. Later profiles need `root` for their
packages: run `sudo termios setup apply PROFILE`; the per-user files then go
to the user who ran `sudo`.

The script, profiles, and checks are managed by the app: an app update that
ships a newer `termios setup` replaces them, so local edits there do not last.
Custom profiles belong in `~/.config/termios-setup/profiles` (see
[Custom profiles](#custom-profiles)).

### A newer version

To use a newer `termios setup` than the app ships, download the repository
at a branch or commit and install that copy into `~/.local`, which the app
does not touch and which comes first on `PATH` after `termios setup base`:

```sh
cd /tmp
wget -O termios.tar.gz https://github.com/xalrk/termios/archive/refs/heads/master.tar.gz
tar -xzf termios.tar.gz
sh termios-master/tools/setup/install.sh
termios setup list
```

`install.sh` copies the script to `~/.local/bin` and the profiles to
`~/.local/share/termios/setup`; `sh install.sh /usr/local/other` installs
elsewhere. The script also runs in place, as
`sh termios-master/tools/setup/termios-setup`, without installing. Remove
`~/.local/bin/termios-setup` to return to the app's copy.

## Commands

| Command | Effect |
|---|---|
| `termios setup base` | Apply the base profile. |
| `termios setup apply PROFILE...` | Apply profiles; a profile's `requires:` list is applied first. |
| `termios setup list` | List profiles and whether each has been applied. |
| `termios setup show PROFILE` | Print a profile's packages, plan, and script. |
| `termios setup status [PROFILE...]` | Check applied profiles; exit status 1 when one is incomplete. |
| `termios setup test PROFILE...` | Run a profile's smoke test. |
| `termios setup doctor` | Check DNS, HTTPS, clock, free space, repositories, `PATH`, and the terminal, and print fixes. |
| `termios setup doctor agent` | Also check what AI coding-agent tools rely on; see [Agent tools](#agent-tools). |
| `termios setup run-file FILE\|URL` | Show a profile from a file or an `https://` URL, then apply it after confirmation. |

Options:

| Option | Effect |
|---|---|
| `-n`, `--dry-run` | Print the plan and every command without changing anything. |
| `-y`, `--yes` | Accept the plan and use the default for each unanswered question. |
| `--keepalive` | Run `termios keepalive on` for the duration of the run and `off` afterwards. |
| `--sha256 HASH` | With `run-file`: accept the script without a prompt when its SHA-256 matches. |
| `--save` | With `run-file`: keep the profile in `~/.config/termios-setup/profiles`. |

Every run prints its plan first: the packages to install, the files to
change, and the questions' answers. The run then asks for one confirmation
unless `--yes` is given. Applying a profile again installs only what is
missing and rewrites only its own blocks in dotfiles, so reruns are safe.

## Answers without a terminal

Each question has an environment variable, `TERMIOS_SETUP_` followed by the
name in the table. A variable that is set, even to an empty string, answers
the question; `--yes` uses the default for the rest. Git's name and email
have no default: without an answer, Git identity is left unset and the run
says how to set it later.

```sh
TERMIOS_SETUP_GIT_NAME='Ada Lovelace' TERMIOS_SETUP_GIT_EMAIL=ada@example.org \
TERMIOS_SETUP_SHELL=zsh TERMIOS_SETUP_TZ=Europe/London termios setup base --yes
```

Secrets are never taken from variables. The SSH key passphrase is typed into
`ssh-keygen`, and the GitHub sign-in happens in the browser, so neither
reaches the shell history, the environment, or the screen.

## Base profile

| Question | Default | Effect |
|---|---|---|
| `MIRROR` | `https://dl-cdn.alpinelinux.org/alpine` | Writes `/etc/apk/repositories` with `main` and `community` for the installed release over HTTPS; other `@tagged` lines are kept and the previous file is saved as `repositories.termios-setup.bak`. |
| `SHELL` | `ash` | `bash` or `zsh` installs that shell and makes it the login shell. |
| `EDITOR` | `nano` | `vim` or `both`; also sets `EDITOR`, `VISUAL`, and `core.editor`. |
| `TMUX` | `yes` | Installs tmux and writes a `~/.tmux.conf` with mouse support if none exists. |
| `MAN` | `no` | Installs `mandoc`, `man-pages`, and `apropos`. |
| `TZ` | current zone, else UTC | Links `/etc/localtime`. |
| `ADD_USER` | none | Creates a user in the `wheel` group and installs `doas`, asking for a password when there is a terminal. It writes no `doas` rule: in Termios `sudo` asks on the device, and the app keeps the rule that lets the password make a member of `wheel` `root` only while "Administrator commands" is Off. |
| `GIT_NAME`, `GIT_EMAIL` | none | Git identity. |

The base profile always installs `ca-certificates`, `curl`, `git`, `less`, the
OpenSSH client, `tzdata`, `musl-locales`, `ripgrep`, `fd`, `jq`, `xz`, `zstd`,
and the common terminfo entries. Git also gets `init.defaultBranch=main`,
`pull.rebase=false`, and `fetch.prune=true` when they are unset.

The dotfiles get marked blocks that later runs replace; text outside the
markers is left alone:

- `~/.profile`: `TERM` (default `xterm-256color`, the app's terminal),
  `COLORTERM`, `LANG=C.UTF-8`, `EDITOR`, `PAGER=less`, both `~/.local/bin` and
  `/usr/local/bin` on `PATH`, and `ENV=~/.shrc` so `ash` reads interactive
  settings;
- `~/.shrc`: aliases (`ll`, `la`, `gs`, `gl`, `gd`) and a bare `$` prompt
  (`#` for `root`), leaving the whole screen for commands and output; `pwd`
  shows the working directory;
- `~/.bashrc` or `~/.zshrc` and `~/.zprofile` when that shell is chosen.

The runtime does not set `NO_COLOR`, so programs print in colour.
`export NO_COLOR=1` in `~/.profile` turns colour off for programs that
follow the `NO_COLOR` convention.

## Profiles

Sizes are the growth of the guest filesystem when the profile is applied on
top of `base`, measured by the `setup-tests` workflow with LLDB, podman-remote,
and all three editors selected; see
[TOOL_COMPATIBILITY.md](TOOL_COMPATIBILITY.md) for times and results. Without
LLDB, `c-cpp` is smaller; packages shared with an earlier profile are counted
once.

| Profile | Installs | Questions | Size |
|---|---|---|---:|
| `base` | see above | see above | 37 MiB with the defaults; 93 MiB with bash, vim, and man pages |
| `git-ssh` | `git`, OpenSSH client, `ssh-keygen`; ed25519 key, `ssh-agent` block, host key check, connection test, optional SSH commit signing | `SSH_KEY`, `SSH_COMMENT`, `SSH_PASSPHRASE` (`ask` or `none`), `SSH_AGENT`, `GIT_HOST`, `GIT_SIGNING` | under 0.1 MiB |
| `github-cli` | `gh`; browser set to `termios open`, optional sign-in and `gh auth setup-git` | `GH_LOGIN`, `GH_PROTOCOL` | 40 MiB |
| `node` | Node.js 24 LTS, npm; `~/.npmrc` with `prefix=~/.local`; pnpm and Yarn on request | `NODE_EXTRA` (`pnpm`, `yarn`, `both`, `none`) | 111 MiB |
| `bun` | Bun 1.4.4 musl build, checksum-pinned, in `/usr/local/bin` |  | 95 MiB |
| `python` | Python 3.14, pip, `~/.venv`, uv | `PY_VENV`, `PY_UV` | 94 MiB |
| `c-cpp` | `build-base` (GCC, make), Clang, CMake, Ninja (samurai), pkg-config, gdb; LLDB on request | `LLDB` | 660 MiB |
| `go` | Go 1.26, `GOTOOLCHAIN=local` |  | 359 MiB |
| `rust` | `rust`, `cargo`, `build-base` |  | 614 MiB |
| `java` | OpenJDK 21 JDK, `JAVA_HOME` |  | 298 MiB |
| `ruby` | Ruby 3.4, Bundler, `GEM_HOME` in the home directory |  | 27 MiB |
| `php` | PHP 8.5 with phar, openssl, mbstring, curl, iconv, ctype, tokenizer; Composer |  | 19 MiB |
| `lua` | Lua 5.4, LuaRocks |  | 2.1 MiB |
| `zig` | Zig 0.16 |  | 500 MiB |
| `sqlite` | `sqlite3` |  | 1.9 MiB |
| `containers` | Docker CLI; `podman-remote` on request; optional `DOCKER_HOST` | `PODMAN`, `DOCKER_HOST` | 81 MiB |
| `editors` | Neovim, Helix, or micro | `EDITORS` | 56 MiB |
| `net-tools` | `drill`, `mtr`, `nmap`, `socat`, `websocat` |  | 17 MiB |
| `glibc-compat` | `gcompat`, `libgcc`, `libstdc++` |  | 0.4 MiB |
| `agent-cli` | GNU tools, `bash`, ripgrep, Git, `less`, OpenSSH client, `curl`, `libgcc`, `libstdc++`, tmux, ncurses tools, `inotify-tools`; see [Agent tools](#agent-tools) |  | 16 MiB |

Notes on individual profiles:

- `git-ssh` creates `~/.ssh/id_ed25519` unless it exists, sets mode 600 on the
  private key, and checks the host key before trusting it. For `github.com`
  the key must match a fingerprint GitHub publishes; for other hosts the
  fingerprint is shown for confirmation. The connection test reports whether
  the host already knows the key, and the public key is printed for adding to
  the account. With signing on, Git signs commits and tags with the SSH key
  and gets an `allowed_signers` file for verifying them.
- `github-cli` points `gh`'s browser setting at `termios open` (or
  `xdg-open`), so `gh auth login --web` opens the sign-in page in Safari
  while `gh` shows the one-time code. The guest has no keyring, so `gh`
  stores its token in `~/.config/gh/hosts.yml`, which the profile restricts
  to mode 600.
- `node`: the runtime starts every program named `node` with `--jitless`,
  `--no-lazy`, and `--max-old-space-size=512` (`kernel/exec.c`), and loads the
  app's fetch and WebAssembly polyfills from `/lib` when they exist. As a
  result, V8 (Node's JavaScript engine) runs in its interpreter, `WebAssembly`
  is absent unless a polyfill provides it, and the heap is limited to 512 MiB.
  `ISH_NODE_NO_ARG_INJECTION=1` in the environment turns the flags off for that
  program. Alpine's `nodejs` package ships without `corepack`, so pnpm and
  Yarn come from Alpine's `pnpm` and `yarn` packages.
- `bun` installs the release that `scripts/package-bun-rootfs.py` pins for
  the app's root filesystem. The download URL and SHA-256 are shown in the
  plan, and the archive is checked before installation.
- `python` creates `~/.venv` (alias `venv` activates it); Alpine's Python is
  marked externally managed, so `pip` installs into virtual environments.
  `UV_PYTHON_DOWNLOADS=never` stops `uv` from fetching Python builds, which
  target glibc.
- `go` sets `GOTOOLCHAIN=local`, so a module that asks for a newer Go fails
  with a message instead of downloading a toolchain. The runtime sets
  `GOMAXPROCS=2` and `GODEBUG=asyncpreemptoff=1` (see
  [LIMITATIONS.md](LIMITATIONS.md#runtime-compatibility-settings)).
- `rust` uses Alpine's `rust` and `cargo`; `rustup`'s default toolchains
  target glibc hosts.
- `containers` installs the Docker client and optionally `podman-remote`.
  No container engine can run in the guest: the runtime has no namespaces,
  cgroups, or overlay mounts. Point the clients at an engine on another
  machine with `DOCKER_HOST=ssh://user@host` (the profile can write it to
  `~/.profile`).
- `glibc-compat` installs `gcompat`, which provides the glibc loader name
  `/lib/ld-linux-aarch64.so.1` and maps glibc symbols to musl. A small C
  program built against glibc runs. Ubuntu 24.04's `jq` does not: programs
  built against glibc 2.38 or later call C23 entry points such as
  `__isoc23_strtol`, which gcompat does not provide, and some older names such
  as `gamma` are missing too. The same failure occurs natively on Alpine:
  the limit lies in gcompat.

## Agent tools

AI coding-agent command-line tools are installed separately, usually with
`npm` or as a native binary from their publisher. The `agent-cli` profile
installs what such tools expect to find, without installing any of them:
`bash`, GNU `coreutils`, `findutils`, `grep`, `sed`, `diffutils`, `patch`,
`procps`, `file`, Git, ripgrep, `less`, the OpenSSH client, `curl`, CA
certificates, `libgcc` and `libstdc++` for native binaries, tmux, the ncurses
tools, and `inotify-tools`. Add the `node` profile for tools distributed
through npm.

`termios setup doctor agent` adds checks for what these tools rely on:

| Check | Passes when |
|---|---|
| `HOME` | A file can be created in the home directory. |
| `TMPDIR` | A script can be written to and run from `TMPDIR` (default `/tmp`). |
| TTY | `stty raw -echo` succeeds and the previous settings come back. |
| Colours | `tput colors` reports 256 or more, and `COLORTERM` is `truecolor` or `24bit`. |
| HTTPS | `https://api.github.com` answers, besides the DNS, HTTPS, and clock checks of the plain `doctor`. |
| Memory | At least 1 GiB is available; less gives a warning. |
| inotify | `inotifywait` reports a file created in a temporary directory within 10 seconds. Runtimes from before [inotify support](FSNOTIFY.md) accept the watch but deliver no event; there the check warns and file watchers have to poll. |
| ripgrep | `rg --version \| cat` prints the version: Rust programs fail this under runtimes from before the fix for `poll()` entries with no events, which made them abort at startup. |

## Custom profiles

A profile is a shell file named `NAME.sh` with a comment header. Profiles are
looked up, first match first, in the directories listed in
`TERMIOS_SETUP_PROFILES` (colon-separated), `~/.config/termios-setup/profiles`,
`/etc/termios-setup/profiles`, and the installed set, so a file in
`~/.config/termios-setup/profiles` replaces a built-in profile of the same
name.

When `root` works on another user's home (`login-as`, or `sudo termios
setup apply`), that user's `~/.config/termios-setup/profiles` is skipped,
because a file there would run as `root`. The per-user files of a profile
(`ts_block`, `git config`, keys, a Python environment) are then written as
that user, and a start file that is a link is left alone.

```sh
# termios setup profile
# name: datasci
# summary: Python with NumPy and pandas from Alpine
# packages: python3 py3-numpy py3-pandas
# requires: python

profile_plan() {
    ts_info "~/.profile block: PYTHONSTARTUP"
}

profile_apply() {
    ts_block "$TS_HOME/.profile" datasci <<'EOF'
export PYTHONSTARTUP="$HOME/.pythonrc"
EOF
}

profile_test() {
    python3 -c 'import numpy, pandas; print(numpy.__version__, pandas.__version__)'
}
```

| Header | Meaning |
|---|---|
| `name` | Profile name: lower case letters, digits, `-`, and `_`. |
| `summary` | One line for `list`. |
| `packages` | Alpine packages installed before `profile_apply`; `status` checks them. |
| `optional` | Packages the profile may install; shown by `show`. |
| `requires` | Profiles applied first when not applied yet. |

A profile can define these hooks, all optional: `profile_plan` prints planned
changes, `profile_pre` runs before the packages are installed, `profile_apply`
makes the changes, `profile_check` decides `status` (default: all packages
installed), and `profile_test` is the smoke test. Hooks run in a subshell with
these helpers:

| Helper | Use |
|---|---|
| `ts_ask VAR "question" default` | Sets `TS_VAR` from `TERMIOS_SETUP_VAR`, the terminal, or the default. |
| `ts_yesno VAR "question" yes\|no` | As `ts_ask`, normalised to `yes` or `no`. |
| `ts_confirm "question"` | True with `--yes` or when the user answers yes. |
| `ts_do CMD...` | Runs and prints a command; prints it only in a dry run. |
| `ts_apk_add PKG...` | Installs the missing packages. |
| `ts_apk_add_optional PKG...` | Installs the packages the repositories offer, and warns about the rest. |
| `ts_fetch URL FILE SHA256` | HTTPS download, refused without a 64-digit checksum, removed on mismatch. |
| `ts_block FILE NAME` | Replaces the block `NAME` in `FILE` with standard input. |
| `ts_write_new FILE MODE` | Writes standard input to `FILE` only if it does not exist. |
| `ts_own PATH...` | Gives files to the target user when running as root for someone else. |
| `ts_info`, `ts_warn`, `ts_die` | Output. |

`TS_HOME` and `TS_USER` name the user whose files are configured: the user
who ran `doas` or `sudo`, otherwise the current user.

### Profiles from a file or a URL

```sh
termios setup run-file ./datasci.sh
termios setup run-file https://example.org/profiles/datasci.sh --save
```

`run-file` accepts only `https://` URLs, prints the whole script with line
numbers and its SHA-256, and asks before running the script, even with
`--yes`. Without a terminal the script runs only with `--sha256` set to the
hash of the reviewed script.

## Phone defaults

The profiles set a few defaults chosen from measurements of the
`setup-tests` workflow on a 4-CPU AArch64 runner; the before and after
times are in [TOOL_COMPATIBILITY.md](TOOL_COMPATIBILITY.md#phone-defaults).

| Setting | Profile | Measured in the guest |
|---|---|---|
| `ZSTD_NBTHREADS=0` (zstd uses every CPU) | `base` | 256 MiB: 40 s with one thread, 6.5 s with four |
| `feature.manyFiles=true` (index version 4, untracked cache) | `base` | three `git status` runs: 0.40 s before, 0.30 s after |
| npm: `audit=false`, `fund=false`, `progress=false`, `update-notifier=false`, `prefer-offline=true` | `node` | cold `npm ci`: 22 s with npm's defaults; a second install from the cache: 14 s |
| `MAKEFLAGS=-jN`, N the number of CPUs | `c-cpp` | Lua 5.4.8: 362 s with `-j1`, 187 s with `-j2`, 103 s with `-j4` |

Three other defaults were measured and left as they are:

- pip keeps compiling bytecode at install time. `--no-compile` made the
  install 31 s shorter, but the runtime sets `PYTHONDONTWRITEBYTECODE=1`, so
  without the compiled files every later start of a program pays about 2 s
  more for the same imports.
- `xz` already uses every CPU by default (256 MiB: 270 s with one thread,
  85 s with four). For new archives zstd is faster still: `tar -cf - DIR |
  zstd -o DIR.tar.zst`.
- `gzip -1` saved only 20% over the default `-6` (86 s against 108 s).

## Phone tips

- **Disk space.** Each profile's size is listed above; the JDK, Zig, and the
  C and Rust toolchains are the largest. `termios setup doctor` reports the
  device's free space through `termios info`. Remove a toolchain with
  `apk del`, and clear `~/.cache`, `~/.npm`, and `~/go/pkg/mod` when space runs
  low.
- **Long installs.** iOS suspends Termios shortly after it leaves the
  foreground, which pauses every guest process, including `apk`. Run long
  installs with `--keepalive`, or run `termios keepalive on` before starting
  and `termios keepalive off` afterwards
  (see [GUEST_COMMANDS.md](GUEST_COMMANDS.md#termios-keepalive)). Keep-alive
  shows the location indicator and uses more battery.
- **Mirrors.** `TERMIOS_SETUP_MIRROR` selects a closer mirror from
  <https://mirrors.alpinelinux.org/>; it must be an HTTPS URL. Packages are
  verified against Alpine's signed indexes whatever the mirror.
- **Network checks.** When `apk` cannot fetch, `termios setup doctor` shows
  whether DNS, HTTPS, or the clock is at fault.
- **Narrow screens.** The prompt keeps the command on its own line; landscape
  orientation or a smaller font gives tools that assume 80 columns more room.
