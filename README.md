<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/termios-wordmark-dark.svg">
    <img src="docs/images/termios-wordmark-light.svg" alt="Termios" width="440">
  </picture>
</h1>

Termios is a Linux terminal for iPhone and iPad. It runs an AArch64 Alpine Linux userland inside an ordinary iOS app, with no virtual machine, jailbreak or JIT.

Termios is a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit). ios-linuxkit grew out of [ish-arm64](https://github.com/OpenMinis/ish-arm64), the fork of [iSH](https://ish.app/) that added the ARM64 Linux engine.

## Status

Termios is at an early stage. It tracks ios-linuxkit 2.6.1 and has not yet been validated on a physical device. The app bundle, executable, home-screen name, icon and default bundle identifier (`dev.termios.app`) are Termios; the Xcode scheme and target names still carry the upstream names.

What this fork adds to ios-linuxkit:

- an [IPA build workflow](#on-github-actions) that builds and packages the app on a hosted macOS runner, so a Mac is not required;
- [native programs](docs/NATIVE_PROGRAMS.md): iOS programs bundled with the app as frameworks run as guest commands, their file access held inside the guest's files; every build carries a native `rg` (ripgrep);
- [guest commands](docs/GUEST_COMMANDS.md): one command, `termios`, gives Linux programs links, notifications, sharing, dialogs, Shortcuts, media, text recognition, MIDI, device information, a web view and more;
- a [guest permission policy](docs/GUEST_POLICY.md): a native broker decides what Linux programs may do on the phone and asks in native consent prompts; grants for a session end when the app goes to the background, and listening on the network is off until allowed;
- [files in and out](docs/FILES.md): the app's own folder in the Files app (On My iPhone > Termios), mounted at `/mnt/Termios`; folders mounted from the Files app, import, export and the Inbox;
- [Shortcuts](docs/SHORTCUTS.md) in both directions: `termios shortcut` runs a shortcut from Linux, and the Run Command, Run Script File and Open Terminal with Command actions let shortcuts and automations run Linux commands (off until allowed in Settings);
- [background work](docs/BACKGROUND.md): keep-alive, busy jobs and notifications that ask;
- [kept programs](docs/KEEP.md): `termios keep` keeps a long-lived terminal program running between visits and starts it again where it left off after the app was stopped;
- a [sessions dashboard](docs/SESSIONS.md): one screen with the terminal sessions, kept programs, jobs, busy work and questions from programs, with actions on each, and `termios sessions` for programs;
- [widgets and a Live Activity](docs/WIDGETS.md) for kept programs, in a separate widget build (`Termios-widgets.ipa`);
- [logging in from another computer](docs/INBOUND_ACCESS.md): `termios sshd` sets up an SSH server with keys only, on the phone alone until allowed further, and `termios session` shares terminal sessions;
- [FUSE](docs/FUSE.md) in the emulated kernel, for `sshfs`, `rclone mount` and other unmodified FUSE daemons;
- a [job spool](docs/JOB_SPOOL.md): `termios job` queues commands for the `termios jobd` daemon to run later, and `termios service` keeps it running and, once enabled, starts it with Linux; installed with the app, and the Shortcuts action Queue Job lets an automation queue a job that runs a template defined in Linux (off until allowed in Settings > Permissions);
- [inotify](docs/FSNOTIFY.md) in the emulated kernel, with an optional backend for changes made outside the emulator;
- [terminal changes](docs/manual/getting-started.md#the-terminal): key bar, hardware keyboard, compose box, sessions and tabs, search, copy and paste;
- [Termux compatibility](docs/TERMUX_COMPAT.md): `termux-*` commands and `pkg` for scripts written for Termux;
- [guest setup](docs/GUEST_SETUP.md): `termios setup`, installed with the app, and its profiles for language toolchains, tools and agent programs;
- [remote execution](docs/REMOTE_EXECUTION.md): `termios remote` runs selected commands on a faster machine over SSH;
- [snapshots](docs/SNAPSHOTS.md) and a [session journal](docs/SESSION_JOURNAL.md): guest tools, installed by hand, that keep deduplicated snapshots of directory trees (`termios snapshot`) and record what each shell was running when the app was ended (`termios journal`);
- [MCP server](tools/termios-mcp/README.md): `termios mcp` offers the guest commands as an MCP server for agent programs in the guest;
- the [host bus](docs/HOST_BUS.md): a message channel between guest programs and services in the app, with an SSH key agent whose keys stay in the Secure Enclave and a clipboard service;
- the [JIT lane](docs/JIT_LANE.md): `termios jit` runs `tsc` and esbuild in a web view with a JIT, off until allowed;
- [building iOS apps in the guest](docs/BUILDING_IOS_APPS.md) from Objective-C, C and C++ sources, and wrapping static web apps as iOS apps;
- a [self-test](docs/SELFTEST.md), `termios selftest`, that checks what works on a device;
- [developer mode](docs/DEVELOPER_MODE.md): change and test the app's own guest scripts and its terminal page on the phone, with no rebuild, and export the changes for a commit (off by default; turning it on needs Face ID, Touch ID or the passcode);
- runtime fixes that let more programs run, with the results per tool in [Tool compatibility](docs/TOOL_COMPATIBILITY.md);
- [release tooling](docs/RELEASES.md): a workflow that builds release packages and an AltStore/SideStore source.

The Linux side of the runtime and the app's platform-independent parts are tested in CI on Linux and macOS runners, and CI builds the app for a device. CI also launches the app in the iOS simulator and runs its self-test there. The code that guest programs can reach was reviewed before the first installation on a device, and the findings were fixed. Nothing has been tested on a device; [First session on a device](docs/DEVICE_DAY.md) lists what to check.

## How it works

Linux programs run unmodified. The app interprets their AArch64 instructions with the Asbestos threaded-code interpreter and answers their system calls from a Linux-compatible kernel implemented in user space: processes, signals, pipes, sockets and a filesystem with Linux ownership and permissions. The terminal is xterm.js in a web view.

The interpreter works within iOS's restrictions on executable memory, which makes it slower than native code. The iOS app sandbox is the security boundary; the runtime does not isolate hostile guest code from the app. Read [Limitations](docs/LIMITATIONS.md) and [SECURITY.md](SECURITY.md) before relying on it.

[Architecture](docs/ARCHITECTURE.md) describes the interpreter, memory model and kernel in detail.

## Building

### On GitHub Actions

The `IPA build` workflow in `.github/workflows/unsigned-ipa.yml` builds the `iSH-ARM64` scheme for a device. It runs on pushes to `integration` and `master` that change the app, the Xcode project, the kernel and emulator sources, `tools/native/` or the workflow, or from the Actions tab with **Run workflow**, and uploads two artifacts:

| Artifact | Contents |
|---|---|
| `Termios.ipa` | The app. |
| `Termios-probe.ipa` | The app with the `NativeProbe.framework` test program, run in the terminal as `native-probe`. |

The `Simulator tests` workflow in `.github/workflows/sim-tests.yml` builds the same scheme for the arm64 iOS simulator on one macOS runner, launches the app, checks that the shell starts and that the app is still running 15 seconds later, and then runs [`tests/sim/selftest.sh`](tests/sim/selftest.sh) in the guest through the app's [self-test mode](docs/SELFTEST.md#in-the-ios-simulator), including `termios selftest --quick`. A failed self-test check fails the job, as do a failed launch or relaunch. It runs on pushes to `integration` that change the app, the Xcode project, the kernel and emulator sources or the workflow, or from the Actions tab with **Run workflow**, where the `ref` input builds another branch or commit with the workflow's test scripts.

Workflow builds use the bundle identifier `dev.termios.app` and the app group `group.dev.termios.app`. Each package is signed ad hoc and carries the app-group entitlement the app reads at startup. It needs to be signed again with your own Apple development identity before a device accepts it; sideloading tools usually replace the identifiers with ones registered to your account.

### With Xcode

[iOS application](docs/IOS_APPLICATION.md) covers the requirements, schemes, root filesystem packaging and signing settings.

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

[Installing](docs/INSTALLING.md) describes how release packages and the SideStore and AltStore source will be installed and updated once the first release is published. After installing, [Guest setup](docs/GUEST_SETUP.md) turns the minimal Alpine system into a development machine with `termios setup`.

## Documentation

New users start with the [manual](docs/manual/README.md); the [documentation index](docs/README.md) lists every guide and report.

### Using Termios

| Document | Use it for |
|---|---|
| [Manual](docs/manual/README.md) | Using Termios, from installing to troubleshooting. |
| [First session on a device](docs/DEVICE_DAY.md) | Checking a new device or build, with the self-test and a results table. |
| [Installing](docs/INSTALLING.md) | Installing and updating release packages with SideStore or AltStore. |
| [Guest commands](docs/GUEST_COMMANDS.md) | The `termios` command: links, notifications, sharing, dialogs, speech, Shortcuts, media, text recognition, MIDI, device information, web preview and driver, app installation, keep-alive, clipboard and location. |
| [Files](docs/FILES.md) | Mounting folders from the Files app, importing, exporting and the Inbox. |
| [Background work](docs/BACKGROUND.md) | Keeping programs running in the background, busy jobs and notifications that ask. |
| [Kept programs](docs/KEEP.md) | Returning to a running program at once, and resuming it after the app was stopped. |
| [Sessions dashboard](docs/SESSIONS.md) | Seeing and steering everything running in the guest from one screen, and `termios sessions`. |
| [Widgets](docs/WIDGETS.md) | Home Screen and Lock Screen widgets and a Live Activity for kept programs, in the widget build. |
| [Logging in from another computer](docs/INBOUND_ACCESS.md) | SSH into the guest, shared terminal sessions, tmux, screen and mosh. |
| [Guest permission policy](docs/GUEST_POLICY.md) | What Linux programs may do on the phone, and the prompts that ask before they do it. |
| [Remote execution](docs/REMOTE_EXECUTION.md) | Remote execution: run heavy commands on a faster machine over SSH (`tools/remote-run`). |
| [Self-test](docs/SELFTEST.md) | Checking a device with `termios selftest` and reading its report. |
| [Termux compatibility](docs/TERMUX_COMPAT.md) | `termux-*` commands and `pkg` for scripts written for Termux. |
| [Guest setup](docs/GUEST_SETUP.md) | Turning the minimal Alpine system into a development machine with `termios setup`. |
| [Tool compatibility](docs/TOOL_COMPATIBILITY.md) | Which tools work under the emulator, as measured in CI. |
| [MCP server](tools/termios-mcp/README.md) | Calling the guest commands from MCP clients, such as agent programs, in the guest. |
| [Limitations](docs/LIMITATIONS.md) | Security, compatibility and unsupported workloads. |

### Building and changing Termios

| Document | Use it for |
|---|---|
| [iOS application](docs/IOS_APPLICATION.md) | Xcode schemes, rootfs packaging and host integration. |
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

Dated reports under [`docs/reports/`](docs/reports/README.md) record measurements for the revisions they name.

The runtime documents (architecture, Linux development, native offload, AOT, validation and the reports) come from ios-linuxkit and describe the shared runtime; where they say `ios-linuxkit`, the same applies to Termios unless this README says otherwise. The documents about the app's phone features, files, background work, permissions, the self-test and the manual are specific to Termios.

## Upstream

Termios builds on the work of the ios-linuxkit, ish-arm64 and iSH authors. The [ios-linuxkit 2.6.1 README](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md) explains the motivation for the runtime, its ahead-of-time translation experiments and its release history. Termios is an independent fork and is not affiliated with or endorsed by any of these projects.

## Licence

Termios contains work derived from [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit), which is itself derived from [ish-arm64](https://github.com/OpenMinis/ish-arm64) and [ish-app/ish](https://github.com/ish-app/ish) and their dependencies, and is distributed under the same terms: the GNU General Public License version 3 with the additional terms in [LICENSE.IOS](LICENSE.IOS). The full licence text is in [COPYING](COPYING). [LICENSE.md](LICENSE.md) also carries the licence notice inherited from iSH. See also [`docs/legacy/`](docs/legacy/).

The Termios wordmark is drawn from a modified [Major Mono Display](https://fonts.google.com/specimen/Major+Mono+Display), a typeface licensed under the SIL Open Font License 1.1.
