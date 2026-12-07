# Termios manual

This manual takes a new user from installing Termios to working in it every
day. It describes the app as the source code on this branch implements it.
Nothing in Termios has yet run on a physical iPhone or iPad: each
chapter says once what is not yet verified on a device, and
[First session on a device](../DEVICE_DAY.md) is the checklist for finding
out.

## What Termios is

Termios is a terminal app for iPhone and iPad with a Linux system inside it.
The Linux system is Alpine Linux for 64-bit ARM, run by an interpreter inside
the app, so ordinary Linux programs (the shell, `apk`, Python, Git, compilers)
run unmodified on the phone, without a jailbreak, a virtual machine or a
server elsewhere. A command named `termios` lets those programs reach the
phone: notifications, the share sheet, the Files app, the camera, Shortcuts
and a web view for testing web pages.

Termios is a fork of [ios-linuxkit](https://github.com/rcarmo/ios-linuxkit),
which derives from [iSH](https://ish.app/).

## What Termios is not

- Fast. Every instruction is interpreted, because iOS does not let an
  ordinary app generate machine code while it runs. Work that takes seconds on a laptop
  takes tens of times longer.
- A full Linux kernel. There are no kernel modules, containers (Docker),
  systemd, GPU access or graphical desktop. See
  [Limits and known problems](troubleshooting.md#limits-and-known-problems).
- A security boundary. Linux programs run inside the app's process; the iOS
  app sandbox is what protects the rest of the phone.
- Always running. iOS suspends apps in the background; Termios has ways to
  stay awake, each with costs. See [Keeping work alive](background.md).
- Available from the App Store. It is installed by sideloading, and no
  release has been published yet.

## Chapters

| Chapter | Contents |
|---|---|
| [Getting started](getting-started.md) | Installing, updating, first launch, setting up for development, the terminal: keyboard, key bar, compose box, sessions, search, copy and paste, links, settings. |
| [The Linux system](linux.md) | Alpine, installing packages with `apk`, what is slow, where files live, device backups, disk space, networking. |
| [Files in and out](files.md) | Folders from the Files app, the Inbox, exporting, Quick Look, sharing, device backups, the clipboard. |
| [Keeping work alive](background.md) | Keep-alive modes, busy jobs, kept programs, jobs and services, what iOS does in the background, notifications and questions on the lock screen. |
| [Phone features from the command line](phone-features.md) | The `termios` subcommands grouped by task, with an example each, including text recognition, audio playback and MIDI instruments, and working with an agent program on the phone. |
| [Web apps and iOS apps](web-and-apps.md) | Serving and testing web pages, the web driver, building small iOS apps in the guest. |
| [Permissions and safe mode](permissions.md) | What Linux programs may do, servers reachable from other devices, the consent prompt, the activity list, safe mode, developer mode. |
| [Self-test and troubleshooting](troubleshooting.md) | The self-test, what to do when something fails, limits and known problems. |
| [What changed since the fork](since-the-fork.md) | What Termios adds to ios-linuxkit, by area, with the status of each feature. |

The reference documents behind these chapters are listed in the
[documentation index](../README.md).

## Glossary

The manual uses one term for each concept.

| Term | Meaning |
|---|---|
| guest | The Linux system inside Termios: its files, processes and users. "Guest program" means a Linux program. |
| host | iOS and the Termios app around the guest. "Host path" means a path in the app's iOS storage. |
| session | One shell in the terminal, shown as a tab. A window holds up to nine. |
| keep-alive | What Termios does to keep running while it is not on screen: location updates, a silent audio session or a continued-processing task. Controlled by `termios keepalive`. |
| busy job | A piece of work that a guest program declares with `termios busy`, so the keep-alive holds the app only while it runs. |
| capability | One phone feature that the permission policy controls, such as `open.web` or `clipboard.read`. |
| consent prompt | The native Termios window that asks whether a Linux program may use a capability. |
| mount | A folder or file from the Files app made visible inside the guest, usually under `/mnt`. |
| Inbox | The `~/Inbox` directory where files sent to Termios from other apps arrive. |

Two commands share the word "doctor": `termios doctor` is another name for
the whole self-test (`termios selftest`), and `termios keepalive doctor`
explains only whether the keep-alive protects Termios right now.

Every command is written `termios SUBCOMMAND`. Subcommands that the app
does not provide itself, such as `termios busy` and `termios setup`, run the
installed program of that name; [Guest commands](../GUEST_COMMANDS.md)
explains how.
