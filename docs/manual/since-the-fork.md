# What changed since the fork

Part of the [Termios manual](README.md). Termios started from
[ios-linuxkit 2.6.1](https://github.com/rcarmo/ios-linuxkit/blob/v2.6.1/README.md),
which already runs the Alpine guest, the xterm.js terminal with themes, and
folders mounted from the Files app. This page lists what Termios adds.

Status:

- **Built**: the code is in the app and compiles in the `IPA build` workflow.
- **Tested in CI**: a workflow also checks its behaviour, on Linux, macOS or
  an iOS simulator; the note says what.
- **Verified on a device**: tried on an iPhone or iPad. Nothing is in this
  column yet; [First session on a device](../DEVICE_DAY.md) is the plan.

## Building and installing

| Feature | Status | Doc |
|---|---|---|
| An unsigned `.ipa` built on GitHub Actions, without a Mac | Built | [README](../../README.md#on-github-actions) |
| Release packages and a SideStore and AltStore source | Built; release tools tested in CI; nothing published yet | [Installing](../INSTALLING.md) |
| An update installed over the app keeps the Linux systems and the settings | Tested in CI: a build installed over the one before it, over itself and with a higher overlay version in the iOS simulator | [Getting started](getting-started.md#updating-termios) |

## Terminal

| Feature | Status | Doc |
|---|---|---|
| Editable key bar with presets and custom keys | Built; key definitions tested in CI | [Getting started](getting-started.md#the-key-bar) |
| Compose box with dictation and recent texts | Built | [Getting started](getting-started.md#the-compose-box) |
| Up to nine sessions per window, with tabs, states and attention badges | Built | [Getting started](getting-started.md#sessions-and-tabs) |
| Screens restored after iOS ends the app (opt-in) | Built | [Getting started](getting-started.md#sessions-and-tabs) |
| Find bar for the scrollback | Built | [Getting started](getting-started.md#search) |
| Prompt navigation and Copy Last Output (OSC 133) | Built | [Getting started](getting-started.md#copy-and-paste) |
| Question before a multi-line paste into a program without bracketed paste | Built; paste rules tested in CI | [Getting started](getting-started.md#copy-and-paste) |
| Open Link from the long-press menu, for web addresses and OSC 8 links | Built | [Getting started](getting-started.md#links) |
| Notifications from OSC 9 and OSC 777, progress bars from OSC 9;4, optional bell notifications | Built | [Getting started](getting-started.md#notifications-from-programs) |
| Hardware keyboard shortcuts for sessions, find, compose and prompts | Built | [Getting started](getting-started.md#a-hardware-keyboard) |
| Inline images (sixel and iTerm2), optional | Built | [Getting started](getting-started.md#settings) |

## Phone features for Linux programs

| Feature | Status | Doc |
|---|---|---|
| The `termios` command and its subcommands | Built; argument helpers tested in CI | [Guest commands](../GUEST_COMMANDS.md) |
| Notifications and questions answered from the lock screen | Built; answer store tested in CI | [Keeping work alive](background.md#notifications-and-questions) |
| Dialogs, speech, haptics, Shortcuts, share sheet and open-in | Built | [Phone features](phone-features.md) |
| Camera, scanner, photo and contact pickers, text and barcode recognition, recording and transcription | Built | [Phone features](phone-features.md#camera-scanning-and-reading-images) |
| Device facts, torch, brightness, sensors, network, Keychain secrets | Built | [Phone features](phone-features.md#the-device) |
| `/dev/clipboard`, `termios clipboard` and the `pbcopy`-style helpers | Built | [Files in and out](files.md#the-clipboard) |
| `termios mcp`, an MCP server for the commands | Built; tested in CI | [MCP server](../../tools/termios-mcp/README.md) |
| Native iOS programs bundled with the app, and the `native-probe` diagnostic | Built; the probe package is built in CI | [Native programs](../NATIVE_PROGRAMS.md) |
| `rg` as a native program (ripgrep 15.1.0), with the guest's copy as fallback | Built; compared with the guest's `rg`, interrupted and run in pipelines in the simulator self-test | [Native rg](../NATIVE_PROGRAMS.md#native-rg) |
| `termios ocr` as plain text, with `--json`, `--fast`, `--lang` and standard input | Built; text read from a page snapshot in the simulator self-test | [Phone features](phone-features.md#camera-scanning-and-reading-images) |
| Checkbox, date, time and counter dialogs | Built; refused arguments and a timed-out sheet in the simulator self-test | [Phone features](phone-features.md#telling-and-asking-the-person-holding-the-phone) |
| `termios media`, audio playback | Built; played in the simulator self-test | [Phone features](phone-features.md#sound-and-speech) |
| `termios midi` for connected instruments | Built; a loopback pair in the simulator self-test | [Phone features](phone-features.md#midi-instruments) |

## Files

| Feature | Status | Doc |
|---|---|---|
| `termios files`, `mounts`, `export` and `quicklook` | Built | [Files in and out](files.md) |
| Mount paths, read-only mounts and Linux metadata on mounted folders | Built; tested in CI on Linux | [Files](../FILES.md#behaviour-of-mounted-folders) |
| Git settings for repositories in mounted folders (`termios files -d --git`) | Built | [Files](../FILES.md#git-repositories-on-mounted-folders) |
| The Inbox for Open in, Copy to Termios and drag and drop | Built | [Files in and out](files.md#the-inbox) |
| Linux systems kept out of device backups, with a switch to include them | Built; the backup mark tested in CI on macOS | [Files in and out](files.md#device-backups) |
| FUSE in the guest kernel, for `sshfs`, `rclone mount` and libfuse | Built; tested in CI on Linux, natively and in the guest | [FUSE](../FUSE.md) |

## Background work

| Feature | Status | Doc |
|---|---|---|
| Keep-alive with audio, location and continued processing, and `doctor` | Built; release rules tested in CI | [Keeping work alive](background.md#keep-alive) |
| Busy jobs with completion and progress notifications | Built | [Keeping work alive](background.md#busy-jobs) |
| Suspension log, last-exit report, memory budget and the event log | Built; gap detector tested in CI | [Background work](../BACKGROUND.md) |
| Downloads that continue while suspended | Built | [Keeping work alive](background.md#downloads-that-continue-while-suspended) |
| Scheduled background launches | Built | [Background work](../BACKGROUND.md#scheduled-launches) |
| `termios keep`: programs kept between visits and resumed after the app was stopped | Built; tested in CI on Linux with the guest and tmux | [Keeping work alive](background.md#kept-programs) |
| Job spool (`termios job`, `jobd`, `service`), installed with the app, and services started when Linux starts | Built; tested in CI natively and in the guest on Linux | [Keeping work alive](background.md#jobs-and-services) |
| The Queue Job action in Shortcuts | Built; the refusal and the written job checked in the simulator self-test | [Shortcuts](../SHORTCUTS.md#queue-job) |
| `termios sshd`: logging in to the guest over SSH | Built; tested in CI on Linux with the runner as the other computer | [Log in from another computer](../INBOUND_ACCESS.md) |

## Web pages and apps

| Feature | Status | Doc |
|---|---|---|
| `termios serve`, `termios preview` and the `termios web` driver | Built; exercised by the self-test | [Web apps and iOS apps](web-and-apps.md) |
| Building small iOS apps in the guest with `ios-app-build` | Built; tested in CI in the guest on Linux and on an iOS simulator | [Building iOS apps](../BUILDING_IOS_APPS.md) |
| JIT lane: running `tsc` and `esbuild` in a web view | Built: the runner page and guest front end tested in CI in Chrome and Safari; `termios jit-exec` compiles, and checked to be off in the simulator self-test | [JIT lane](../JIT_LANE.md) |
| `termios setup`, installed with the app, and its profiles for a development guest | Built; tested in CI on Linux with the copy the app installs | [Guest setup](../GUEST_SETUP.md) |

## Permissions, checks and diagnostics

| Feature | Status | Doc |
|---|---|---|
| Permission policy, settings screen, safe mode and `termios permissions` | Built; core and broker tested in CI; every command consults it | [Permissions and safe mode](permissions.md) |
| Restrictions on which host folders and settings Linux programs can change | Built; tested in CI | [Guest permission policy](../GUEST_POLICY.md#host-folders-and-preferences) |
| `termios selftest` and `termios facts` | Built; the script tested in CI with stand-in commands, and run in the simulator | [Self-test](../SELFTEST.md) |
| Host bus, with an SSH key agent for keys in the Secure Enclave | Built in the app and the Linux command-line runtime; the bus tested on Linux | [Host bus](../HOST_BUS.md) |
| **Deny for Now**, and answers "for now" ending at the background or after 15 idle minutes | Built; tested with the policy core in CI | [Permissions and safe mode](permissions.md#the-consent-prompt) |
| **Allow servers on the local network** (`net.listen`): servers on the phone only, by default | Built; tested in CI on Linux and in the simulator self-test | [Permissions and safe mode](permissions.md#servers-reachable-from-other-devices) |
| Developer mode: keeping edits to the app's guest scripts, `termios dev`, a terminal page from the guest | Built; its decisions tested on Linux, and checked to be off in the simulator self-test | [Developer mode](../DEVELOPER_MODE.md) |
| A **Last Fault** row in Settings after the app ended on an error in its own code | Built | [Self-test and troubleshooting](troubleshooting.md#the-app) |
