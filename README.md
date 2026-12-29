<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/termios-wordmark-dark.svg">
    <img src="docs/images/termios-wordmark-light.svg" alt="Termios" width="440">
  </picture>
</h1>

Termios is a Linux terminal for iPhone and iPad. No jailbreak is required: it runs unmodified Alpine Linux programs inside an ordinary iOS app, with no virtual machine and no JIT.

Termios is built for real work. AI agents and other long-running programs keep going in the background and can ask for your approval from the lock screen. Linux programs also reach iOS itself, from notifications and Shortcuts to the camera and your files, each behind a permission you control.

Termios began as a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit) and is now developed as an independent project. ios-linuxkit is a fork of [ish-arm64](https://github.com/OpenMinis/ish-arm64), the fork of [iSH](https://ish.app/) that added the ARM64 Linux engine.

## What Termios adds

Termios runs on iPhone with an AI coding agent working inside it. It is based on ios-linuxkit 2.6.1, and this is what it adds:

- **Linux programs connect with the phone.** Through one command, [`termios`](docs/GUEST_COMMANDS.md), programs in the terminal can ask for notifications, the share sheet, dialogs, speech and dictation, the camera and photo library, text recognition, the clipboard, location, Bluetooth LE devices, MIDI, and a web view. [Shortcuts](docs/SHORTCUTS.md) work in both directions: a Linux program can run a shortcut, and a shortcut or automation can run a Linux command. Agents can call the same commands as tools through an [MCP server](tools/termios-mcp/README.md), and the [host bus](docs/HOST_BUS.md) gives programs an SSH key agent whose keys stay in the Secure Enclave.
- **You decide what Linux programs may do.** Every request is checked by a [permission policy](docs/GUEST_POLICY.md) in the app, outside Linux. Sensitive requests ask you in a native prompt, risky ones are off until you turn them on, and a permission given for a session ends when the app goes to the background.
- **Agents work as a normal user.** On the first launch, a [setup screen](docs/manual/getting-started.md#first-launch) creates a normal Linux user and installs the tools you pick, so you can start working without typing any setup commands. Programs run as that user, and the only way to `root` is `sudo`: the app shows you the exact command, and you approve it with Face ID or the device passcode, one command at a time. Because the kernel applies Linux's ownership and permission checks, a program of that user cannot become `root` without that approval ([SECURITY.md](SECURITY.md), [Users and administrator commands](docs/manual/linux.md#users-and-administrator-commands)).
- **Files move both ways.** Termios has its [own folder in the Files app](docs/FILES.md), which Linux sees at `/mnt/Termios`. You can also mount other folders from Files, import and export files, and send files from other apps to an Inbox. For remote folders, the emulated kernel has [FUSE](docs/FUSE.md), which `sshfs` and `rclone mount` need, and its [inotify](docs/FSNOTIFY.md) support tells programs when a file changes.
- **Work continues when you look away.** [Background keep-alive and busy jobs](docs/BACKGROUND.md) keep programs running, and [kept programs](docs/KEEP.md) start again where they left off after iOS stopped the app. A [sessions dashboard](docs/SESSIONS.md) shows everything that runs on one screen, while [widgets and a Live Activity](docs/WIDGETS.md) show what kept programs are doing. To run commands later or keep servers up, there is a [job spool with services](docs/JOB_SPOOL.md), including ready-made definitions for Redis, nginx, and PostgreSQL. You can [log in from another computer](docs/INBOUND_ACCESS.md) over SSH and share a terminal session. [Snapshots](docs/SNAPSHOTS.md) record directory trees, and a [session journal](docs/SESSION_JOURNAL.md) records what each shell was doing.
- **Faster where iOS allows it.** Linux programs are interpreted, since iOS does not let an app generate machine code, and Termios works around that in three ways. [Native programs](docs/NATIVE_PROGRAMS.md) bundled with the app run as ordinary commands at full speed, and every build carries a native `rg` (ripgrep). The [JIT lane](docs/JIT_LANE.md) runs `tsc` and esbuild in a web view, where iOS does allow machine code to be generated. For the heaviest work, [remote execution](docs/REMOTE_EXECUTION.md) sends the commands you choose to a faster machine over SSH.
- **More Linux software runs.** Fixes in the interpreter and the kernel let more programs run unmodified, and [Tool compatibility](docs/TOOL_COMPATIBILITY.md) has the results for each tool. [`termios setup`](docs/GUEST_SETUP.md) installs toolchains and tools from profiles. Scripts written for Termux, the Android terminal, find [`pkg` and the `termux-*` commands](docs/TERMUX_COMPAT.md) here too.
- **The terminal is made for a touch screen.** It has a [key bar, a compose box, sessions and tabs, and search](docs/manual/getting-started.md#the-terminal), and it supports hardware keyboards.
- **You don't need a Mac to build or test Termios.** An [IPA build workflow](#on-github-actions) packages the app on GitHub's machines, and the IPA also [builds on Linux without Xcode](tools/local-build/README.md). The [self-test](docs/SELFTEST.md) runs in the iOS simulator in CI, and on a device with `termios selftest`. With [developer mode](docs/DEVELOPER_MODE.md), you can change the app's own scripts on the phone without a rebuild. There is also [release tooling](docs/RELEASES.md) for an AltStore and SideStore source, and Linux programs on the phone can [build iOS apps](docs/BUILDING_IOS_APPS.md) from Objective-C, C, and C++ sources.

The manual's [What Termios adds](docs/manual/what-termios-adds.md) page lists the features one by one, with the automatic checks each one has.

CI tests the Linux side of the runtime and the app's platform-independent parts on Linux and macOS, builds the app for a device, and runs the app's self-test in the iOS simulator. On an iPhone, the app installs, finishes its self-test without a failed check, and runs a coding agent in the terminal. Before the first installation on a device, the code that guest programs can reach was reviewed, and the findings were fixed. The normal-user boundary and `sudo` were reviewed independently in several rounds, with each round's findings fixed, and a CI suite attacks that boundary as an ordinary user.

## How it works

Linux programs run unmodified. The app interprets their AArch64 (64-bit ARM) instructions with the Asbestos threaded-code interpreter, and a Linux-compatible kernel inside the app answers their system calls. That kernel provides processes, signals, pipes, sockets, and a filesystem with Linux ownership and permissions. What you see and type into is xterm.js, a terminal that runs in a web view.

Interpreting works within iOS's restrictions on executable memory, but it is slower than native code. The iOS app sandbox is the security boundary; the runtime does not isolate hostile guest code from the app. Inside Linux, the normal user keeps programs away from `root`, as far as the emulated kernel is correct. [Limitations](docs/LIMITATIONS.md) and [SECURITY.md](SECURITY.md) have the details.

[Architecture](docs/ARCHITECTURE.md) describes the interpreter, memory model, and kernel in detail.

## Building

### On GitHub Actions

The `IPA build` workflow in `.github/workflows/unsigned-ipa.yml` builds the `iSH-ARM64` scheme for a device. You can start it from the Actions tab with **Run workflow**, and it also runs on pushes to `integration` and `master` that change the app, the Xcode project, the kernel and emulator sources, `tools/native/`, or the workflow. Each run uploads three artifacts:

| Artifact | Contents |
|---|---|
| `Termios.ipa` | The app. |
| `Termios-probe.ipa` | The app with the `NativeProbe.framework` test program, run in the terminal as `native-probe`. |
| `Termios-widgets.ipa` | The app with the [widget extension](docs/WIDGETS.md) (`io.github.xalrk.termios.widgets`). |

The `Simulator tests` workflow in `.github/workflows/sim-tests.yml` builds the same scheme for the arm64 iOS simulator on one macOS runner. It launches the app, checks that the shell starts, and checks that the app is still running 15 seconds later. After a set of touch checks, [`tests/sim/selftest.sh`](tests/sim/selftest.sh) runs in the guest (the Linux system inside the app) through the app's [self-test mode](docs/SELFTEST.md#in-the-ios-simulator), including `termios selftest --quick`. A failed touch or self-test check fails the job, as does a failed launch or relaunch.

Pushes to `integration` that change the app, the Xcode project, the kernel and emulator sources, or the workflow start these tests. You can also start them from the Actions tab with **Run workflow**, where the `ref` input builds another branch or commit with the workflow's test scripts.

Workflow builds use the bundle identifier `io.github.xalrk.termios` and the app group `group.io.github.xalrk.termios`. Each package is signed ad hoc and carries the app-group entitlement that the app reads at startup. Before a device accepts the package, you have to sign it again with your own Apple development identity; sideloading tools usually replace the identifiers with ones registered to your account.

### With Xcode

[iOS application](docs/IOS_APPLICATION.md) covers the requirements, schemes, root filesystem packaging, and signing settings. The app bundle, executable, home-screen name, icon, and default bundle identifier (`io.github.xalrk.termios`) are Termios, while the Xcode scheme and target names still carry the upstream names.

### Without Xcode

[Building the IPA without Xcode](tools/local-build/README.md) builds both IPAs on Linux or macOS with a Swift toolchain, a Darwin SDK bundle, and meson. The outputs of Apple's own tools (storyboards, asset catalog, and App Intents metadata) and `Rg.framework` come from the `IPA build` workflow's `apple-outputs` artifact, checked against the tree by hash.

### On AArch64 Linux

The runtime also builds as a command-line program for development and testing:

```sh
git clone --recurse-submodules https://github.com/xalrk/termios.git
cd termios
CC=clang make build-arm64-linux
./build-arm64-linux/ish -r / /bin/echo hello
```

[Linux development](docs/LINUX_DEVELOPMENT.md) lists the packages to install, how to create an Alpine filesystem, and the test targets.

## Installing

Termios is installed by sideloading. Until the first release is out, install a build you made yourself, either from Xcode with your own development team or with a sideloading tool that signs the `.ipa` with your Apple ID. Apps signed with a free Apple ID expire after seven days and have to be refreshed.

[Installing](docs/INSTALLING.md) describes how to install and update release packages through SideStore and AltStore, starting with the first release. On the first launch, a setup screen creates your Linux user and installs the tools you pick; `termios setup` adds more later ([Guest setup](docs/GUEST_SETUP.md)).

## Documentation

New users start with the [manual](docs/manual/README.md); the [documentation index](docs/README.md) lists every guide and report.

### Using Termios

| Document | Use it for |
|---|---|
| [Manual](docs/manual/README.md) | Using Termios, from installing to troubleshooting. |
| [Installing](docs/INSTALLING.md) | Installing and updating release packages with SideStore or AltStore. |
| [Guest commands](docs/GUEST_COMMANDS.md) | The `termios` command: links, notifications, sharing, dialogs, speech, Shortcuts, media, text recognition, MIDI, Bluetooth LE, device information, web preview and driver, app installation, keep-alive, clipboard, and location. |
| [Files](docs/FILES.md) | Mounting folders from the Files app, importing, exporting, and the Inbox. |
| [Background work](docs/BACKGROUND.md) | Keeping programs running in the background, busy jobs, and notifications that ask you a question. |
| [Kept programs](docs/KEEP.md) | Returning to a running program at once, and resuming it after the app was stopped. |
| [Sessions dashboard](docs/SESSIONS.md) | Seeing and controlling everything running in the guest from one screen, and `termios sessions`. |
| [Widgets](docs/WIDGETS.md) | Home Screen and Lock Screen widgets and a Live Activity for kept programs, in the widget build. |
| [Logging in from another computer](docs/INBOUND_ACCESS.md) | SSH into the guest, shared terminal sessions, tmux, screen, and mosh. |
| [Guest permission policy](docs/GUEST_POLICY.md) | What Linux programs may do on the phone, and the prompts that ask before they do it. |
| [Remote execution](docs/REMOTE_EXECUTION.md) | Running heavy commands on a faster machine over SSH (`tools/remote-run`). |
| [Self-test](docs/SELFTEST.md) | Checking a device with `termios selftest` and reading its report. |
| [Termux compatibility](docs/TERMUX_COMPAT.md) | `pkg` and the `termux-*` commands for scripts written for Termux, with what each command does here. |
| [Guest setup](docs/GUEST_SETUP.md) | Turning the minimal Alpine system into a development machine with `termios setup`. |
| [Tool compatibility](docs/TOOL_COMPATIBILITY.md) | Which tools work under the emulator, as measured in CI. |
| [MCP server](tools/termios-mcp/README.md) | Calling the guest commands from MCP clients, such as agent programs, in the guest. |
| [Limitations](docs/LIMITATIONS.md) | Security, compatibility, and unsupported workloads. |

### Building and changing Termios

| Document | Use it for |
|---|---|
| [iOS application](docs/IOS_APPLICATION.md) | Xcode schemes, rootfs packaging, and host integration. |
| [Building without Xcode](tools/local-build/README.md) | Building both IPAs on Linux or macOS from the Xcode project, without Xcode. |
| [Linux development](docs/LINUX_DEVELOPMENT.md) | Building, fakefs creation, command-line use, and diagnostics. |
| [Building iOS apps](docs/BUILDING_IOS_APPS.md) | Building iOS apps in the guest from Objective-C, C, and C++ sources. |
| [JIT lane](docs/JIT_LANE.md) | Running JavaScript tools such as `tsc` and esbuild in a web view with a JIT. |
| [Native programs](docs/NATIVE_PROGRAMS.md) | Running iOS programs bundled with the app as guest commands. |
| [Releases](docs/RELEASES.md) | Version numbers and the release workflow. |
| [Developer mode](docs/DEVELOPER_MODE.md) | Changing the app's guest scripts and terminal page on the phone, without a rebuild. |
| [Validation](docs/VALIDATION.md) | Test checks, reports, and failure rules. |
| [Contributing](docs/CONTRIBUTING.md) | Change and documentation requirements. |

### Internals

| Document | Use it for |
|---|---|
| [Architecture](docs/ARCHITECTURE.md) | Interpreter, memory, kernel, and host boundaries. |
| [Native offload](docs/NATIVE_OFFLOAD.md) | Replacing guest commands with native handlers. |
| [inotify](docs/FSNOTIFY.md) | File-change notification in the emulated kernel. |
| [FUSE](docs/FUSE.md) | The kernel side of FUSE, for `sshfs` and other FUSE daemons. |
| [Host bus](docs/HOST_BUS.md) | The message channel between guest programs and host services. |

### Reports

Dated reports under [`docs/legacy/reports/`](docs/legacy/reports/README.md) record measurements for the revisions they name.

The runtime documents (architecture, Linux development, native offload, AOT, validation, and the reports) come from ios-linuxkit and describe the shared runtime. Where they say `ios-linuxkit`, the same applies to Termios unless this README says otherwise. Documents about the app's phone features, files, background work, permissions, and self-test are specific to Termios, and so is the manual.

## Origins

Termios builds on the work of the ios-linuxkit, ish-arm64, and iSH authors. The [ios-linuxkit 2.6.1 README](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md) explains the motivation for the runtime, its ahead-of-time translation experiments, and its release history. Termios is an independent project and is not affiliated with or endorsed by any of these projects.

## Licence

Termios is licensed under the GNU General Public License, version 3: see [LICENSE](LICENSE). It contains work derived from [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit), [ish-arm64](https://github.com/OpenMinis/ish-arm64) and [ish-app/ish](https://github.com/ish-app/ish) and their dependencies; [NOTICE.md](NOTICE.md) carries iSH's own licence statements. See also [`docs/legacy/`](docs/legacy/).

The Termios wordmark is drawn from a modified [Major Mono Display](https://fonts.google.com/specimen/Major+Mono+Display), a typeface licensed under the SIL Open Font License 1.1.
