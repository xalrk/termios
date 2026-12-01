# Termios

Termios is a Linux terminal for iPhone and iPad. It runs an AArch64 Alpine Linux userland inside an ordinary iOS app, with no virtual machine, jailbreak or JIT.

Termios is a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit), which derives from [iSH](https://ish.app/). The repository, code and build targets use the lowercase name `termios`.

## Status

Termios is at an early stage. It tracks ios-linuxkit 2.6.1 and has not yet been validated on a physical device. The app bundle, executable and home-screen name are Termios; the default bundle identifier in `app/iSH.xcconfig` and the Xcode scheme and target names still carry the upstream names.

The changes in this fork so far:

- a GitHub Actions workflow that builds the iOS app on a hosted macOS runner and packages it as an `.ipa`, so a Mac is not required;
- the Termios display name, and the bundle identifier `dev.termios.app` for workflow builds;
- [native programs](docs/NATIVE_PROGRAMS.md): iOS programs bundled with the app as frameworks run as guest commands, with a probe program for checking a device.
- [guest commands](docs/GUEST_COMMANDS.md) that give Linux programs access to the phone through one command, `termios`: links and other apps (`termios open`), notifications (`termios notify`), the share sheet, dialogs, speech and haptics, Shortcuts, device information (`termios info`), background keep-alive (`termios keepalive on`), a web preview and a scriptable web view for testing web apps served from the guest (`termios preview`, `termios web`), handing a built app package to an installer app (`termios install-ipa`), a self-test that checks what works on a device (`termios selftest`), and Termux:API-compatible `termux-*` commands and `pkg` so scripts written for Termux run unchanged where iOS allows.

## How it works

Linux programs run unmodified. The app interprets their AArch64 instructions with the Asbestos threaded-code interpreter and answers their system calls from a Linux-compatible kernel implemented in user space: processes, signals, pipes, sockets and a filesystem with Linux ownership and permissions. The terminal is xterm.js in a web view.

The interpreter works within iOS's restrictions on executable memory, which makes it slower than native code. The iOS app sandbox is the security boundary; the runtime does not isolate hostile guest code from the app. Read [Limitations](docs/LIMITATIONS.md) and [SECURITY.md](SECURITY.md) before relying on it.

[Architecture](docs/ARCHITECTURE.md) describes the interpreter, memory model and kernel in detail.

## Building

### On GitHub Actions

The `IPA build` workflow in `.github/workflows/unsigned-ipa.yml` builds the `iSH-ARM64` scheme for a device. It runs on pushes to the `dev`, `integration` and `feature/` branches, or from the Actions tab with **Run workflow**, and uploads two artifacts:

| Artifact | Contents |
|---|---|
| `Termios.ipa` | The app. |
| `Termios-probe.ipa` | The app with the `NativeProbe.framework` test program, run in the terminal as `native-probe`. |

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

Termios is not distributed through the App Store or TestFlight, and this repository publishes no release builds. Install a build you made yourself, either from Xcode with your own development team or with a sideloading tool that signs the `.ipa` with your Apple ID. Apps signed with a free Apple ID expire after seven days and have to be refreshed.

[Installing](docs/INSTALLING.md) describes how release packages and the SideStore and AltStore source will be installed and updated once the first release is published. After installing, [Guest setup](docs/GUEST_SETUP.md) turns the minimal Alpine system into a development machine with `termios-setup`.

## Documentation

New users start with the [manual](docs/manual/README.md); the [documentation index](docs/README.md) lists every guide and report.

### Using Termios

| Document | Use it for |
|---|---|
| [Manual](docs/manual/README.md) | Using Termios, from installing to troubleshooting. |
| [First session on a device](docs/DEVICE_DAY.md) | Checking a new device or build, with the self-test and a results table. |
| [Installing](docs/INSTALLING.md) | Installing and updating release packages with SideStore or AltStore. |
| [Guest commands](docs/GUEST_COMMANDS.md) | The `termios` command: links, notifications, sharing, dialogs, speech, Shortcuts, media, device information, web preview and driver, app installation, keep-alive, clipboard and location. |
| [Files](docs/FILES.md) | Mounting folders from the Files app, importing, exporting and the Inbox. |
| [Background work](docs/BACKGROUND.md) | Keeping programs running in the background, busy jobs and notifications that ask. |
| [Guest permission policy](docs/GUEST_POLICY.md) | What Linux programs may do on the phone, and the prompts that ask before they do it. |
| [Remote execution](docs/REMOTE_EXECUTION.md) | Remote execution: run heavy commands on a faster machine over SSH (`tools/remote-run`). |
| [Self-test](docs/SELFTEST.md) | Checking a device with `termios selftest` and reading its report. |
| [Termux compatibility](docs/TERMUX_COMPAT.md) | `termux-*` commands and `pkg` for scripts written for Termux. |
| [termios-mcp](tools/termios-mcp/README.md) | Calling the guest commands from MCP clients, such as agent programs, in the guest. |
| [Limitations](docs/LIMITATIONS.md) | Security, compatibility and unsupported workloads. |

### Building and changing Termios

| Document | Use it for |
|---|---|
| [iOS application](docs/IOS_APPLICATION.md) | Xcode schemes, rootfs packaging and host integration. |
| [Linux development](docs/LINUX_DEVELOPMENT.md) | Building, fakefs creation, command-line use and diagnostics. |
| [Building iOS apps](docs/BUILDING_IOS_APPS.md) | Building iOS apps in the guest from Objective-C, C and C++ sources. |
| [JIT lane](docs/JIT_LANE.md) | Running JavaScript tools such as `tsc` and esbuild in a web view with a JIT; the app side is not built yet. |
| [Native programs](docs/NATIVE_PROGRAMS.md) | Running iOS programs bundled with the app as guest commands. |
| [Validation](docs/VALIDATION.md) | Test checks, reports and failure rules. |
| [Contributing](docs/CONTRIBUTING.md) | Change and documentation requirements. |

### Internals

| Document | Use it for |
|---|---|
| [Architecture](docs/ARCHITECTURE.md) | Interpreter, memory, kernel and host boundaries. |
| [Native offload](docs/NATIVE_OFFLOAD.md) | Replacing guest commands with native handlers. |

### Reports

Dated reports under [`docs/reports/`](docs/reports/README.md) record measurements for the revisions they name.

The runtime documents (architecture, Linux development, native offload, AOT, validation and the reports) come from ios-linuxkit and describe the shared runtime; where they say `ios-linuxkit`, the same applies to Termios unless this README says otherwise. The documents about the app's phone features, files, background work, permissions, the self-test and the manual are specific to Termios.

## Upstream

Termios builds on the work of the ios-linuxkit and iSH authors. The [ios-linuxkit 2.6.1 README](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md) explains the motivation for the runtime, its ahead-of-time translation experiments and its release history. Termios is an independent fork and is not affiliated with or endorsed by either project.

## Licence

Termios contains work derived from [ish-app/ish](https://github.com/ish-app/ish) and its dependencies, and is distributed under the same terms: the GNU General Public License version 3 with the additional terms in [LICENSE.IOS](LICENSE.IOS). See [LICENSE.md](LICENSE.md) and [`docs/legacy/`](docs/legacy/).
