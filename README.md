# Termios

Termios is a Linux terminal for iPhone and iPad. It runs an AArch64 Alpine Linux userland inside an ordinary iOS app, with no virtual machine, jailbreak or JIT.

Termios is a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit), which derives from [iSH](https://ish.app/). The repository, code and build targets use the lowercase name `termios`.

## Status

Termios is at an early stage. It tracks ios-linuxkit 2.6.1 and has not yet been validated on a physical device. The app product and bundle identifiers still carry the upstream names; expect them to change.

The changes in this fork so far:

- a GitHub Actions workflow that builds the iOS app on a hosted macOS runner and packages it as an `.ipa`, so a Mac is not required.

In development:

- running native programs bundled with the app alongside the Linux userland;
- Termios naming for the app product and identifiers.

## How it works

Linux programs run unmodified. The app interprets their AArch64 instructions with the Asbestos threaded-code interpreter and answers their system calls from a Linux-compatible kernel implemented in user space: processes, signals, pipes, sockets and a filesystem with Linux ownership and permissions. The terminal is xterm.js in a web view.

The interpreter works within iOS's restrictions on executable memory, which makes it slower than native code. The iOS app sandbox is the security boundary; the runtime does not isolate hostile guest code from the app. Read [Limitations](docs/LIMITATIONS.md) and [SECURITY.md](SECURITY.md) before relying on it.

[Architecture](docs/ARCHITECTURE.md) describes the interpreter, memory model and kernel in detail.

## Building

### On GitHub Actions

The `IPA build` workflow in `.github/workflows/unsigned-ipa.yml` builds the `iSH-ARM64` scheme for a device and uploads `LinuxKit.ipa` as an artifact. Start it from the Actions tab with **Run workflow**.

The package is signed ad hoc and carries the app-group entitlement the app reads at startup. It needs to be signed again with your own Apple development identity before a device accepts it.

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

## Documentation

| Document | Use it for |
|---|---|
| [Documentation index](docs/README.md) | Choosing the maintained guide or dated report. |
| [Architecture](docs/ARCHITECTURE.md) | Interpreter, memory, kernel and host boundaries. |
| [iOS application](docs/IOS_APPLICATION.md) | Xcode schemes, rootfs packaging and host integration. |
| [Linux development](docs/LINUX_DEVELOPMENT.md) | Building, fakefs creation, command-line use and diagnostics. |
| [Native offload](docs/NATIVE_OFFLOAD.md) | Replacing guest commands with native handlers. |
| [Limitations](docs/LIMITATIONS.md) | Security, compatibility and unsupported workloads. |
| [Validation](docs/VALIDATION.md) | Test checks, reports and failure rules. |
| [Contributing](docs/CONTRIBUTING.md) | Change and documentation requirements. |

The documents under `docs/` come from ios-linuxkit and describe the shared runtime. Where they say `ios-linuxkit`, the same applies to Termios unless this README says otherwise. Dated reports under [`docs/reports/`](docs/reports/) record upstream measurements for the revisions they name.

## Upstream

Termios builds on the work of the ios-linuxkit and iSH authors. The [ios-linuxkit 2.6.1 README](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md) explains the motivation for the runtime, its ahead-of-time translation experiments and its release history. Termios is an independent fork and is not affiliated with or endorsed by either project.

## Licence

Termios contains work derived from [ish-app/ish](https://github.com/ish-app/ish) and its dependencies, and is distributed under the same terms: the GNU General Public License version 3 with the additional terms in [LICENSE.IOS](LICENSE.IOS). See [LICENSE.md](LICENSE.md) and [`docs/legacy/`](docs/legacy/).
