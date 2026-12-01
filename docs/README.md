# Documentation

The maintained documentation describes the current `master` branch. Dated evidence and superseded instructions are kept under `reports/` and `legacy/`.

Latest Linux experiment: [fresh AOT phase profiles and capacity-neutral block hashing](reports/audits/AOT_PHASE_PROFILE_2026-11-16.md), following the [selected-image RSS tranche](reports/audits/AOT_RSS_OPTIM_2026-11-16.md). Selected-image RSS is lower, but no AOT break-even is demonstrated through count64. Apple/device qualification remains blocked on the required environment.

## Maintained guides

| File | Subject |
|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | ARM64 decoder, gadget interpreter, memory model, userspace kernel and host boundaries. |
| [LINUX_DEVELOPMENT.md](LINUX_DEVELOPMENT.md) | AArch64 Linux build, fakefs, command-line use and diagnostics. |
| [IOS_APPLICATION.md](IOS_APPLICATION.md) | Xcode schemes, rootfs packaging, signing boundary and embedding interfaces. |
| [NATIVE_AOT_BUILD_PLAN.md](NATIVE_AOT_BUILD_PLAN.md) | Build, train, link, run and measure Linux AOT. |
| [NATIVE_AOT_ARTIFACT_KIT.md](NATIVE_AOT_ARTIFACT_KIT.md) | Freeze a guest, restore inputs, validate and publish a reusable build. |
| [NATIVE_AOT_IOS.md](NATIVE_AOT_IOS.md) | Build, sign and test an accelerated iOS app. |
| [MEMORY_ADMISSION.md](MEMORY_ADMISSION.md) | Portable default-off admission, conservative backing debt, Linux sampling and deferred Darwin contract. |
| [NATIVE_OFFLOAD.md](NATIVE_OFFLOAD.md) | Startup registration, legacy/cooperative ownership, guest VFS, cancellation, restricted TCP and test-only local-copy contracts. |
| [GUEST_COMMANDS.md](GUEST_COMMANDS.md) | The `termios` guest command: conventions, exit statuses and an index of the subcommands, with one page per area in [guest-commands/](guest-commands/): links and other apps, notifications and downloads, dialogs and speech, web preview and web driver, media, and device information. |
| [SELFTEST.md](SELFTEST.md) | `termios selftest`: the on-device self-test, its guided checks and its report format. |
| [GUEST_POLICY.md](GUEST_POLICY.md) | What Linux programs may do on the phone: capabilities, prompts, Keychain storage, termios-permissions JSON. |
| [BACKGROUND.md](BACKGROUND.md) | Background work: keep-alive modes, busy jobs, suspensions, events, notifications that ask, memory, scheduled launches. |
| [FILES.md](FILES.md) | Mounting folders from the Files app, importing, exporting and the inbox. |
| [termios-mcp](../tools/termios-mcp/README.md) | MCP server that exposes the guest commands as tools to MCP clients in the guest. |
| [HOST_BUS.md](HOST_BUS.md) | The host bus: a guest-to-app message channel at `/dev/termios-bus`, its protocol, policy and client tool. |
| [JIT_LANE.md](JIT_LANE.md) | Running TypeScript and esbuild in a hidden web view with a JIT: runner page, adapters, guest front end, app contract and status. |
| [BUILDING_IOS_APPS.md](BUILDING_IOS_APPS.md) | Building iOS apps in the guest with `tools/ios-app-build`: toolchain, mini-SDK, packaging and limits. |
| [NATIVE_PROGRAMS.md](NATIVE_PROGRAMS.md) | Native programs bundled as frameworks: bundle keys, loading, rebound imports and limits. |
| [NETLINK_TAILSCALE.md](NETLINK_TAILSCALE.md) | Opt-in read-only interface discovery, isolated Tailscale probe and networking limits. |
| [VALIDATION.md](VALIDATION.md) | Build and runtime tests, results and failure rules. |
| [LIMITATIONS.md](LIMITATIONS.md) | Security model, compatibility shims, incomplete facilities and unsupported workloads. |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Source, test and documentation requirements for changes. |
| [INSTALLING.md](INSTALLING.md) | Installing and updating release packages with SideStore or AltStore, free Apple ID limits and checksums. |
| [RELEASES.md](RELEASES.md) | App versions, Apple build numbers, Git tags and release checks. |

## Reports

Reports record a result at a named date or revision. Paths, package versions and pass counts in these files may be obsolete.

| Directory | Contents |
|---|---|
| [reports/audits/](reports/audits/) | Source and upstream comparison audits. |
| [reports/benchmarks/ARM_LINUX_POKE_2026-09-05.md](reports/benchmarks/ARM_LINUX_POKE_2026-09-05.md) | CPU poke profiling, paired ARM Linux measurements and limitations. |
| [reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md](reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md) | Load-dispatch profiling, precise fault-PC regression and paired measurements against 2.1.2. |
| [reports/benchmarks/game/](reports/benchmarks/game/) | Benchmarks Game harness and per-language results. |
| [reports/benchmarks/historical/](reports/benchmarks/historical/) | Retired x86/ARM64 compatibility and performance comparisons. |
| [reports/releases/](reports/releases/) | Source-release validation, production baseline and staging records; latest: [2.6.0](reports/releases/IOS_LINUXKIT_2.6.0.md). |
| [reports/workloads/](reports/workloads/) | Workload investigations such as `go-gte`. |

## Provenance

- [legacy/ORIGINAL_ISH_README_2026-05.md](legacy/ORIGINAL_ISH_README_2026-05.md) preserves the pre-rewrite fork README and its embedded upstream material.
- [legacy/](legacy/) also contains upstream translations and the superseded May 2026 Chinese backend guide.
- [SECURITY.md](../SECURITY.md) defines the security model.
- [LICENSE.md](../LICENSE.md) and [LICENSE.IOS](../LICENSE.IOS) contain licence terms.

Generated `fastlane/README.md` and executable `.pi/skills/*/SKILL.md` files serve their associated tools. Vendored component notes under `app/terminal/` describe only the bundled third-party assets at their named revisions.
