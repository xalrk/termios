<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/termios-wordmark-dark.svg">
    <img src="docs/images/termios-wordmark-light.svg" alt="Termios" width="440">
  </picture>
</h1>

Termios is a Linux terminal for iPhone and iPad. No jailbreak is required: it runs unmodified Alpine Linux programs inside an ordinary iOS app, with no virtual machine and no JIT.

Termios is built for real work. AI agents and other long-running programs keep going in the background and can ask for your approval from the lock screen. Linux programs also reach iOS itself, from notifications and Shortcuts to the camera and your files, each behind a permission you control.

Termios began as a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit) and is now developed as an independent project. ios-linuxkit is a fork of [ish-arm64](https://github.com/OpenMinis/ish-arm64), the fork of [iSH](https://ish.app/) that added the ARM64 Linux engine.

## Status

Termios is at an early stage, but it already runs on an iPhone, with an AI coding agent working inside it. It is based on ios-linuxkit 2.6.1. The app bundle, executable, home-screen name, icon and default bundle identifier (`io.github.xalrk.termios`) are Termios; the Xcode scheme and target names still carry the upstream names.

What Termios adds to ios-linuxkit, in short:

- **Linux programs connect with the phone.** Through one command, [`termios`](docs/GUEST_COMMANDS.md), programs in the terminal can ask for a set of phone features, each within the permissions described in the next point: notifications, the share sheet, dialogs, speech and dictation, the camera and photo library, text recognition, the clipboard, location, Bluetooth LE devices, MIDI and a web view. [Shortcuts](docs/SHORTCUTS.md) work in both directions: a Linux program runs a shortcut, and a shortcut or automation runs a Linux command. An [MCP server](tools/termios-mcp/README.md) offers the same commands to agent programs, the [host bus](docs/HOST_BUS.md) gives programs an SSH key agent whose keys stay in the Secure Enclave, and [widgets and a Live Activity](docs/WIDGETS.md) show what kept programs are doing.
- **You decide what they may do.** A [permission policy](docs/GUEST_POLICY.md) in the app, outside Linux, checks every request. Sensitive ones ask in a native prompt, the risky ones are off until you turn them on, and a grant for a session ends when the app goes to the background.
- **Agents work as a normal user.** On the first launch a [setup screen](docs/manual/getting-started.md#first-launch) creates a normal Linux user and installs the tools you pick, so nothing needs to be typed before work can start. Programs run as that user, and `sudo` is the only way to `root`: the app shows the exact command and you approve it with Face ID or the device passcode, one command at a time. The kernel applies Linux's ownership and permission checks, so a program of the user cannot become `root` without that approval ([SECURITY.md](SECURITY.md), [Users and administrator commands](docs/manual/linux.md#users-and-administrator-commands)).
- **Files move both ways.** The app has its [own folder in the Files app](docs/FILES.md), mounted in Linux at `/mnt/Termios`. Other folders from Files can be mounted, files can be imported and exported, and files sent from other apps arrive in an Inbox. The emulated kernel has [FUSE](docs/FUSE.md), for `sshfs` and `rclone mount`, and [inotify](docs/FSNOTIFY.md).
- **Work continues when you look away.** [Background keep-alive and busy jobs](docs/BACKGROUND.md) keep programs running, [kept programs](docs/KEEP.md) start again where they left off after iOS stopped the app, and a [sessions dashboard](docs/SESSIONS.md) shows everything that runs on one screen. A [job spool and services](docs/JOB_SPOOL.md) run commands later or keep servers up, with ready-made definitions for Redis, nginx and PostgreSQL. You can [log in from another computer](docs/INBOUND_ACCESS.md) over SSH and share a terminal session. [Snapshots](docs/SNAPSHOTS.md) and a [session journal](docs/SESSION_JOURNAL.md) record directory trees and what each shell was doing.
- **Faster where iOS allows it.** iOS does not let an app generate machine code, so Linux programs are interpreted. Termios works around that in three ways. [Native programs](docs/NATIVE_PROGRAMS.md) bundled with the app run as ordinary commands at full speed, and every build carries a native `rg` (ripgrep). The [JIT lane](docs/JIT_LANE.md) runs `tsc` and esbuild in a web view, which has a JIT. [Remote execution](docs/REMOTE_EXECUTION.md) sends chosen commands to a faster machine over SSH.
- **More Linux software runs.** Fixes in the interpreter and the kernel let more programs run unmodified; [Tool compatibility](docs/TOOL_COMPATIBILITY.md) has the results per tool. [`termios setup`](docs/GUEST_SETUP.md) installs toolchains and tools from profiles, and scripts written for Termux find [`pkg` and the `termux-*` commands](docs/TERMUX_COMPAT.md).
- **A terminal made for a touch screen.** A [key bar, a compose box, sessions and tabs, search](docs/manual/getting-started.md#the-terminal) and hardware keyboard support.
- **No Mac needed to build or check it.** An [IPA build workflow](#on-github-actions) packages the app on a hosted runner, the IPA also [builds on Linux without Xcode](tools/local-build/README.md), the app runs its [self-test](docs/SELFTEST.md) in the iOS simulator in CI and on a device with `termios selftest`, and [developer mode](docs/DEVELOPER_MODE.md) changes the app's own scripts on the phone without a rebuild. There is also [release tooling](docs/RELEASES.md) for an AltStore and SideStore source, and the guest can [build iOS apps](docs/BUILDING_IOS_APPS.md) from Objective-C, C and C++ sources.

[What Termios adds](docs/manual/what-termios-adds.md) in the manual lists the features one by one, with how far each has been tested.

The Linux side of the runtime and the app's platform-independent parts are tested in CI on Linux and macOS runners, and CI builds the app for a device. CI also launches the app in the iOS simulator and runs its self-test there. On an iPhone, the app installs, finishes its self-test without a failed check, and runs a coding agent in the terminal. The code that guest programs can reach was reviewed before the first installation on a device, and the findings were fixed. The normal-user boundary and `sudo` were reviewed independently in several rounds, each round's findings were fixed, and a CI suite runs those attacks as an ordinary user.

## How it works

Linux programs run unmodified. The app interprets their AArch64 instructions with the Asbestos threaded-code interpreter and answers their system calls from a Linux-compatible kernel implemented in user space: processes, signals, pipes, sockets and a filesystem with Linux ownership and permissions. The terminal is xterm.js in a web view.

The interpreter works within iOS's restrictions on executable memory, which makes it slower than native code. The iOS app sandbox is the security boundary; the runtime does not isolate hostile guest code from the app. Inside Linux, the normal user keeps programs away from `root`, as far as the emulated kernel is correct. Read [Limitations](docs/LIMITATIONS.md) and [SECURITY.md](SECURITY.md) before relying on it.

[Architecture](docs/ARCHITECTURE.md) describes the interpreter, memory model and kernel in detail.

## Building

### On GitHub Actions

The `IPA build` workflow in `.github/workflows/unsigned-ipa.yml` builds the `iSH-ARM64` scheme for a device. It runs on pushes to `integration` and `master` that change the app, the Xcode project, the kernel and emulator sources, `tools/native/` or the workflow, or from the Actions tab with **Run workflow**, and uploads three artifacts:

| Artifact | Contents |
|---|---|
| `Termios.ipa` | The app. |
| `Termios-probe.ipa` | The app with the `NativeProbe.framework` test program, run in the terminal as `native-probe`. |
| `Termios-widgets.ipa` | The app with the [widget extension](docs/WIDGETS.md) (`io.github.xalrk.termios.widgets`). |

The `Simulator tests` workflow in `.github/workflows/sim-tests.yml` builds the same scheme for the arm64 iOS simulator on one macOS runner, launches the app, checks that the shell starts and that the app is still running 15 seconds later, and then runs [`tests/sim/selftest.sh`](tests/sim/selftest.sh) in the guest through the app's [self-test mode](docs/SELFTEST.md#in-the-ios-simulator), including `termios selftest --quick`. A failed self-test check fails the job, as do a failed launch or relaunch. It runs on pushes to `integration` that change the app, the Xcode project, the kernel and emulator sources or the workflow, or from the Actions tab with **Run workflow**, where the `ref` input builds another branch or commit with the workflow's test scripts.

Workflow builds use the bundle identifier `io.github.xalrk.termios` and the app group `group.io.github.xalrk.termios`. Each package is signed ad hoc and carries the app-group entitlement the app reads at startup. It needs to be signed again with your own Apple development identity before a device accepts it; sideloading tools usually replace the identifiers with ones registered to your account.

### With Xcode

[iOS application](docs/IOS_APPLICATION.md) covers the requirements, schemes, root filesystem packaging and signing settings.

### Without Xcode

[Building the IPA without Xcode](tools/local-build/README.md) builds both IPAs on Linux or macOS with a Swift toolchain, a Darwin SDK bundle and meson. The outputs of Apple's own tools (storyboards, asset catalog, App Intents metadata) and `Rg.framework` come from the `IPA build` workflow's `apple-outputs` artifact, checked against the tree by hash.

### On AArch64 Linux

The runtime also builds as a command-line program for development and testing:

```sh
git clone --recurse-submodules https://github.com/xalrk/termios.git
cd termios
CC=clang make build-arm64-linux
./build-arm64-linux/ish -r / /bin/echo hello
```

[Linux development](docs/LINUX_DEVELOPMENT.md) lists the packages to install, how to create an Alpine filesystem and the test targets.

## Installing

Termios is not distributed through the App Store or TestFlight, and no release has been published yet. Install a build you made yourself, either from Xcode with your own development team or with a sideloading tool that signs the `.ipa` with your Apple ID. Apps signed with a free Apple ID expire after seven days and have to be refreshed.

[Installing](docs/INSTALLING.md) describes how release packages and the SideStore and AltStore source will be installed and updated once the first release is published. On the first launch, a setup screen creates your Linux user and installs the tools you pick; [Guest setup](docs/GUEST_SETUP.md) adds more later with `termios setup`.

## Documentation

New users start with the [manual](docs/manual/README.md); the [documentation index](docs/README.md) lists every guide and report.

### Using Termios

| Document | Use it for |
|---|---|
| [Manual](docs/manual/README.md) | Using Termios, from installing to troubleshooting. |
| [Installing](docs/INSTALLING.md) | Installing and updating release packages with SideStore or AltStore. |
| [Guest commands](docs/GUEST_COMMANDS.md) | The `termios` command: links, notifications, sharing, dialogs, speech, Shortcuts, media, text recognition, MIDI, Bluetooth LE, device information, web preview and driver, app installation, keep-alive, clipboard and location. |
| [Files](docs/FILES.md) | Mounting folders from the Files app, importing, exporting and the Inbox. |
| [Background work](docs/BACKGROUND.md) | Keeping programs running in the background, busy jobs and notifications that ask. |
| [Kept programs](docs/KEEP.md) | Returning to a running program at once, and resuming it after the app was stopped. |
| [Sessions dashboard](docs/SESSIONS.md) | Seeing and steering everything running in the guest from one screen, and `termios sessions`. |
| [Widgets](docs/WIDGETS.md) | Home Screen and Lock Screen widgets and a Live Activity for kept programs, in the widget build. |
| [Logging in from another computer](docs/INBOUND_ACCESS.md) | SSH into the guest, shared terminal sessions, tmux, screen and mosh. |
| [Guest permission policy](docs/GUEST_POLICY.md) | What Linux programs may do on the phone, and the prompts that ask before they do it. |
| [Remote execution](docs/REMOTE_EXECUTION.md) | Remote execution: run heavy commands on a faster machine over SSH (`tools/remote-run`). |
| [Self-test](docs/SELFTEST.md) | Checking a device with `termios selftest` and reading its report. |
| [Termux compatibility](docs/TERMUX_COMPAT.md) | `pkg` and the `termux-*` commands for scripts written for Termux, with what each command does here. |
| [Guest setup](docs/GUEST_SETUP.md) | Turning the minimal Alpine system into a development machine with `termios setup`. |
| [Tool compatibility](docs/TOOL_COMPATIBILITY.md) | Which tools work under the emulator, as measured in CI. |
| [MCP server](tools/termios-mcp/README.md) | Calling the guest commands from MCP clients, such as agent programs, in the guest. |
| [Limitations](docs/LIMITATIONS.md) | Security, compatibility and unsupported workloads. |

### Building and changing Termios

| Document | Use it for |
|---|---|
| [iOS application](docs/IOS_APPLICATION.md) | Xcode schemes, rootfs packaging and host integration. |
| [Building without Xcode](tools/local-build/README.md) | Building both IPAs on Linux or macOS from the Xcode project, without Xcode. |
| [Linux development](docs/LINUX_DEVELOPMENT.md) | Building, fakefs creation, command-line use and diagnostics. |
| [Building iOS apps](docs/BUILDING_IOS_APPS.md) | Building iOS apps in the guest from Objective-C, C and C++ sources. |
| [JIT lane](docs/JIT_LANE.md) | Running JavaScript tools such as `tsc` and esbuild in a web view with a JIT. |
| [Native programs](docs/NATIVE_PROGRAMS.md) | Running iOS programs bundled with the app as guest commands. |
| [Releases](docs/RELEASES.md) | Version numbers and the release workflow. |
| [Developer mode](docs/DEVELOPER_MODE.md) | Changing the app's guest scripts and terminal page on the phone, without a rebuild. |
| [Validation](docs/VALIDATION.md) | Test checks, reports and failure rules. |
| [Contributing](docs/CONTRIBUTING.md) | Change and documentation requirements. |

### Internals

| Document | Use it for |
|---|---|
| [Architecture](docs/ARCHITECTURE.md) | Interpreter, memory, kernel and host boundaries. |
| [Native offload](docs/NATIVE_OFFLOAD.md) | Replacing guest commands with native handlers. |
| [inotify](docs/FSNOTIFY.md) | File-change notification in the emulated kernel. |
| [FUSE](docs/FUSE.md) | The kernel side of FUSE, for `sshfs` and other FUSE daemons. |
| [Host bus](docs/HOST_BUS.md) | The message channel between guest programs and host services. |

### Reports

Dated reports under [`docs/legacy/reports/`](docs/legacy/reports/README.md) record measurements for the revisions they name.

The runtime documents (architecture, Linux development, native offload, AOT, validation and the reports) come from ios-linuxkit and describe the shared runtime; where they say `ios-linuxkit`, the same applies to Termios unless this README says otherwise. The documents about the app's phone features, files, background work, permissions, the self-test and the manual are specific to Termios.

## Origins

Termios builds on the work of the ios-linuxkit, ish-arm64 and iSH authors. The [ios-linuxkit 2.6.1 README](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md) explains the motivation for the runtime, its ahead-of-time translation experiments and its release history. Termios is an independent project and is not affiliated with or endorsed by any of these projects.

## Licence

Termios is licensed under the GNU General Public License, version 3: see [LICENSE](LICENSE). It contains work derived from [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit), [ish-arm64](https://github.com/OpenMinis/ish-arm64) and [ish-app/ish](https://github.com/ish-app/ish) and their dependencies; [NOTICE.md](NOTICE.md) carries iSH's own licence statements. See also [`docs/legacy/`](docs/legacy/).

The Termios wordmark is drawn from a modified [Major Mono Display](https://fonts.google.com/specimen/Major+Mono+Display), a typeface licensed under the SIL Open Font License 1.1.
