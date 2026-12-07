# Documentation

The maintained documentation describes the source on the same branch. Dated evidence and superseded instructions are kept under `reports/` and `legacy/`. Nothing in Termios has yet been verified on a physical device; the documents say where behaviour depends on one.

Latest Linux experiment: [fresh AOT phase profiles and capacity-neutral block hashing](reports/audits/AOT_PHASE_PROFILE_2026-11-16.md), following the [selected-image RSS changes](reports/audits/AOT_RSS_OPTIM_2026-11-16.md). Selected-image RSS is lower, but no AOT break-even is demonstrated through count64. Apple/device qualification is blocked until the required environment is available.

## Using Termios

| File | Subject |
|---|---|
| [manual/](manual/README.md) | The user manual: installing, the terminal, the Linux system, files, background work, phone commands, web testing, permissions and troubleshooting, with a glossary. |
| [DEVICE_DAY.md](DEVICE_DAY.md) | Checklist for the first session on a real device: install, the two self-test commands, deeper checks and a results table. |
| [INSTALLING.md](INSTALLING.md) | Installing and updating release packages with SideStore or AltStore once a release is published, free Apple ID limits and checksums. |
| [GUEST_COMMANDS.md](GUEST_COMMANDS.md) | The `termios` command: conventions, exit statuses, how other subcommands run, the clipboard and an index of the subcommands. |
| [guest-commands/links.md](guest-commands/links.md) | `termios open`, `xdg-open`, `share`, `open-in`, `shortcut` and `install-ipa`. |
| [guest-commands/notifications.md](guest-commands/notifications.md) | `termios notify`, `keepalive` and `download`. |
| [guest-commands/dialogs.md](guest-commands/dialogs.md) | `termios dialog`, `say` and `haptic`. |
| [guest-commands/web.md](guest-commands/web.md) | `termios preview`, the `termios web` driver and `termios serve`. |
| [guest-commands/media.md](guest-commands/media.md) | `termios pick`, `camera`, `contacts`, `scan`, `ocr`, `barcode`, `record`, `listen` and `voices`. |
| [guest-commands/device.md](guest-commands/device.md) | `termios info`, `torch`, `brightness`, `audio`, `sensor`, `network`, `auth`, `secret`, `facts` and `selftest`. |
| [REMOTE_EXECUTION.md](REMOTE_EXECUTION.md) | Remote execution: run heavy commands on a faster machine over SSH (`tools/remote-run`). |
| [GUEST_SETUP.md](GUEST_SETUP.md) | First-run setup with termios setup: profiles, sizes, phone tips. |
| [TOOL_COMPATIBILITY.md](TOOL_COMPATIBILITY.md) | Generated table of developer tools under the emulator versus native. |
| [FILES.md](FILES.md) | The shared folder, mounting folders from the Files app, `termios files`, `mounts`, `export` and `quicklook`, and the Inbox. |
| [SHORTCUTS.md](SHORTCUTS.md) | Shortcuts in both directions: `termios shortcut`, and the Run Command, Run Script File and Open Terminal with Command actions. |
| [BACKGROUND.md](BACKGROUND.md) | Background work: keep-alive modes, busy jobs, suspensions, the event log, notifications that ask, memory and scheduled launches. |
| [KEEP.md](KEEP.md) | Kept programs: `termios keep` returns to a running program at once and resumes it after the app was stopped. |
| [SESSIONS.md](SESSIONS.md) | Sessions dashboard: terminal sessions, kept programs, jobs, busy work and questions on one screen, and `termios sessions`. |
| [WIDGETS.md](WIDGETS.md) | Widgets and the Live Activity for kept programs: the widget build, what they show, privacy settings and stale data. |
| [INBOUND_ACCESS.md](INBOUND_ACCESS.md) | Logging in from another computer: `termios sshd`, shared sessions with `termios session`, tmux, screen and mosh. |
| [GUEST_POLICY.md](GUEST_POLICY.md) | The permission policy for Linux programs: capabilities, prompts, Keychain storage, safe mode and `termios permissions`. |
| [TERMUX_COMPAT.md](TERMUX_COMPAT.md) | `termux-*` commands and `pkg` for scripts written for Termux: what works, what differs, what iOS does not allow. |
| [SELFTEST.md](SELFTEST.md) | `termios selftest`: the on-device self-test, its guided checks and its report format. |
| [MCP server](../tools/termios-mcp/README.md) | `termios mcp`, a server that offers the guest commands as tools to MCP clients in the guest. |
| [LIMITATIONS.md](LIMITATIONS.md) | Security model, compatibility settings, incomplete Linux facilities and unsupported workloads. |

## Building and changing Termios

| File | Subject |
|---|---|
| [IOS_APPLICATION.md](IOS_APPLICATION.md) | Xcode schemes, rootfs packaging, signing boundary and embedding interfaces. |
| [LINUX_DEVELOPMENT.md](LINUX_DEVELOPMENT.md) | AArch64 Linux build, fakefs, command-line use and diagnostics. |
| [BUILDING_IOS_APPS.md](BUILDING_IOS_APPS.md) | Building iOS apps in the guest with `tools/ios-app-build`: toolchain, mini-SDK, packaging and limits. |
| [JIT_LANE.md](JIT_LANE.md) | Running TypeScript and esbuild in a hidden web view with a JIT: runner page, adapters, guest front end, app contract and status. |
| [NATIVE_PROGRAMS.md](NATIVE_PROGRAMS.md) | Native programs bundled as frameworks: bundle keys, loading, rebound imports and limits. |
| [NATIVE_AOT_BUILD_PLAN.md](NATIVE_AOT_BUILD_PLAN.md) | Build, train, link, run and measure Linux AOT. |
| [NATIVE_AOT_ARTIFACT_KIT.md](NATIVE_AOT_ARTIFACT_KIT.md) | Freeze a guest, restore inputs, validate and publish a reusable build. |
| [NATIVE_AOT_IOS.md](NATIVE_AOT_IOS.md) | Build, sign and test an accelerated iOS app. |
| [VALIDATION.md](VALIDATION.md) | Build and runtime tests, results and failure rules. |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Source, test and documentation requirements for changes. |
| [RELEASES.md](RELEASES.md) | Release versions, build numbers, tags and the release workflow. |
| [DEVELOPER_MODE.md](DEVELOPER_MODE.md) | Developer mode: changing and testing the app's guest scripts and terminal page on the phone with `termios dev`, without a rebuild, and what turning it on means. |

## Internals

| File | Subject |
|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | ARM64 decoder, gadget interpreter, memory model, userspace kernel and host boundaries. |
| [NATIVE_OFFLOAD.md](NATIVE_OFFLOAD.md) | Startup registration, legacy/cooperative ownership, guest VFS, cancellation, restricted TCP and test-only local-copy contracts. |
| [FSNOTIFY.md](FSNOTIFY.md) | File-change notification: the guest inotify implementation, its watch model, limits and host-watch backend. |
| [FUSE.md](FUSE.md) | FUSE in the emulated kernel: `/dev/fuse`, the `fuse` filesystem type, and running `sshfs` and `rclone mount`. |
| [HOST_BUS.md](HOST_BUS.md) | The host bus: a guest-to-app message channel at `/dev/termios-bus`, its protocol, policy and client tool. |
| [MEMORY_ADMISSION.md](MEMORY_ADMISSION.md) | Portable default-off admission, conservative backing debt, Linux sampling and deferred Darwin contract. |
| [NETLINK_TAILSCALE.md](NETLINK_TAILSCALE.md) | Opt-in read-only interface discovery in the Linux command-line build, an isolated Tailscale probe and networking limits. |

## Reports

Reports record a result at a named date or revision. Paths, package versions and pass counts in these files may be obsolete.

| Directory | Contents |
|---|---|
| [reports/](reports/README.md) | Index of the reports and the most recent ones. |
| [reports/audits/](reports/audits/) | Source and upstream comparison audits. |
| [reports/benchmarks/ARM_LINUX_POKE_2026-09-05.md](reports/benchmarks/ARM_LINUX_POKE_2026-09-05.md) | CPU poke profiling, paired ARM Linux measurements and limitations. |
| [reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md](reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md) | Load-dispatch profiling, precise fault-PC regression and paired measurements against 2.1.2. |
| [reports/benchmarks/game/](reports/benchmarks/game/) | Benchmarks Game harness and per-language results. |
| [reports/benchmarks/historical/](reports/benchmarks/historical/) | Retired x86/ARM64 compatibility and performance comparisons. |
| [reports/releases/](reports/releases/) | Source-release validation, production baseline and staging records; latest: [2.6.1](reports/releases/IOS_LINUXKIT_2.6.1.md). |
| [reports/workloads/](reports/workloads/) | Workload investigations such as `go-gte`. |

## Provenance

- [legacy/ORIGINAL_ISH_README_2026-05.md](legacy/ORIGINAL_ISH_README_2026-05.md) preserves the pre-rewrite fork README and its embedded upstream material.
- [legacy/](legacy/README.md) also contains upstream translations and the superseded May 2026 Chinese backend guide.
- [SECURITY.md](../SECURITY.md) defines the security model and how to report a vulnerability privately.
- [LICENSE.md](../LICENSE.md) and [LICENSE.IOS](../LICENSE.IOS) contain licence terms.

Executable `.pi/skills/*/SKILL.md` files serve their associated tools. Vendored component notes under `app/terminal/` describe only the bundled third-party assets at their named revisions.
