# Security model

Termios runs Linux-compatible guest code (the programs of the Linux system inside the app) in one application process. The outer iOS sandbox is the security boundary; guest users, permissions, and memory mappings do not isolate hostile code from the host application.

The runtime contains a large C and AArch64 assembly codebase. Memory corruption, permission-check gaps, and thread-safety defects are correctness bugs unless they cross the outer sandbox or trigger host-side effects without user consent. Do not use the runtime as a secure container or expose it directly to untrusted workloads.

Host integrations widen guest access:

- realfs and fakefs bind mounts expose selected host-sandbox paths;
- native offload handlers receive guest-controlled arguments and execute as host code;
- spawned native mappings execute host programs outside instruction emulation.

Guest commands and the `/dev/clipboard` and `/dev/location` devices reach phone features only through a native permission broker outside the guest, which the guest can neither read nor change. Depending on the setting for each capability, the broker allows a request, refuses it, or asks the user in a native consent prompt shown by the app, never in the terminal. The broker limits what the documented commands do; it does not confine code that exploits a runtime defect ([guest permission policy](docs/GUEST_POLICY.md)).

Inside the guest, a system set up on the first launch keeps everyday work as a normal user, and `sudo` is how a command becomes `root`. The step to `root` is taken by the app, never by a guest program. `/usr/local/bin/sudo` is a native handler that runs in the task that executed it. It asks the broker for the `admin` capability: the consent prompt shows the exact command, and Face ID, Touch ID, or the device passcode follows. Only on approval does the handler give that task the ids of `root` and execute the command in it, in secure mode (`AT_SECURE`) with a reset environment. There is no setuid helper and no message to forge, no level allows the step without a prompt, and nothing in the guest can change the setting. A traced task, or one with `no_new_privs`, is refused, and a failed exec ends the task instead of returning to the caller with raised ids. The kernel also starts setuid programs (such as `doas`) in secure mode and never raises ids for a script or a traced task.

A failed or cancelled Face ID falls back to the device passcode in the system's own sheet, which no guest program can draw; there is no fallback to the Linux password. The Linux password makes a user `root` only while "Administrator commands" is Off and Termios is not in safe mode: then `sudo` hands over to `doas`, and only then does its rule (`permit :wheel` in `/etc/doas.d/termios.conf`) exist. The app writes that file as `root` when the level is set to Off, removes it when the level is on again or safe mode comes on, and checks it at each launch before any guest program runs, never through a link. If the file cannot be removed, `doas` loses its set-user-ID bit and `sudo` refuses until the file is removed. A password prompt drawn in the terminal can be faked by any program of the user; the system sheet cannot.

The prompt shows the whole command, the folder, the program that asks, where the command was typed, and whether that tab is the one on screen. A command too long to show in full is refused. Where it was typed comes from kernel facts: one of Termios's tabs and the program in front there, or else "NOT a Termios tab" for tmux, ssh, or no terminal, or "BACKGROUND". Whether the tab is on screen comes from the app. These rows tell where a request was not typed; they cannot tell that the owner typed it, since a program running in the tab is its program in front, a background program of the tab can bring itself to the front, and a program of the user can make the user's shell in a tab run a command. The prompt also says when a program of the user can change the folder the command runs in, the program file, or any file or folder named in its arguments.

In safe mode `sudo` refuses. Before the prompt appears, `sudo` gets a descriptor table and folder state of its own, so no other process can move the folder the prompt shows; if a folder is renamed or a program file replaced while the prompt is up, `sudo` refuses. An approved command keeps the caller's terminal (standard input, output, and error) and nothing else of the caller's: other open files are closed and its umask has at least `022`.

The prompt has only Deny and Confirm: Confirm goes straight to the system authentication, and Deny refuses that one command and leaves nothing behind, so the next `sudo` asks again. Both buttons sit in fixed places whatever the command, and a prompt that appears within 3 seconds of the last one takes no tap for 2 seconds and says so, so a tap meant for one prompt cannot approve the next. Approve the prompt only for a command you just typed. There is no level that approves more than one command: no "Always" and no "Ask once per session", since no tie to a tab or session keeps out a program of the same user.

The normal user is meant to be a boundary: a program running as that user, such as an agent program, cannot get `root` or act as `root` without the device owner approving the exact command. For this boundary, the emulated kernel applies the Linux checks: file ownership and mode changes, truncation, times, setuid and setgid bits, mounts of every kind, `chroot`, device files, supplementary groups, the sticky `/tmp`, protected hard and symbolic links, and `/proc/PID/mem`, `maps`, `auxv`, and `process_vm_readv` of other users' and raised processes. What the system runs as `root` at boot or login (session start commands, `termios keep` and `termios service` records, the first-launch setup and its tool profiles, and `termios sshd`) takes nothing from the user's files and does not walk folders the user controls. The app's own writes into a user's home (files shared into Termios) are made with that user's ids. Native programs, which open files without the guest's permission checks, run only for `root`. A program of the user may mount a picked Files folder only below `/mnt`, `/media`, or a folder it owns. A test suite runs these attacks as an ordinary user in CI, and checks that each fails on the code before the fix.

The boundary does not cover a `root` shell inside the user's tmux (any program of the user can type into it), password prompts drawn in the terminal (a program can fake them; the system sheet cannot be faked), or a script or program the user can change, which the prompt names. It holds only as far as the emulated kernel is correct: a runtime defect can cross it, as stated above. Phone features are granted to the Linux system as a whole, not per Linux user ([What the normal user cannot do](docs/manual/linux.md#what-the-normal-user-cannot-do)).

Validate paths, arguments, and data at each integration boundary. Cooperative
offload's retained guest VFS and exclusive-output example improve correctness,
but do not confine hostile host code. Fakefs guest mode bits do not create a
separate host-user security boundary. Partial output may remain after failure or
cancellation; callers must not treat it as a committed result. Read
[offload contracts](docs/NATIVE_OFFLOAD.md) before registering a handler. AOT artifact
manifests detect file changes but provide no signature or archive sandbox. Use
trusted archives, verify separately supplied checksums, and run native import/build
tools with normal user privileges.

Limits a user should know before relying on the app:

- Guest servers are reachable from other apps on the phone through loopback.
  Reaching them from other devices needs **Allow servers on the local
  network** (`net.listen`), off by default. A server that was already
  listening when the setting is turned off keeps listening until it restarts,
  and native programs' own sockets are not covered.
- In developer mode, **Terminal Page from the Guest** loads the page that
  draws the terminal from a folder any guest program can change. That page
  sees all terminal output and can type into the shell.
- `navigator.geolocation` is removed from pages in `termios web` and
  `termios preview` by a script, on a best-effort basis: a frame WebKit runs
  no script in can still reach it, behind WebKit's own prompt.

More limits are listed in [Limitations](docs/LIMITATIONS.md#the-termios-app).

## Reporting a vulnerability

Report security problems privately through GitHub: open this repository's **Security** tab and choose **Report a vulnerability**, or go to <https://github.com/xalrk/termios/security/advisories/new>. The report stays visible only to the maintainers until an advisory is published.

A report is a security problem when guest code crosses the outer iOS sandbox, or triggers a host-side effect without the user's consent. Include the source revision, the iOS version and device, the rootfs (the root filesystem the guest runs), the steps to reproduce the problem, and what an attacker gains. Do not put exploit details, credentials, or private user data anywhere public.

Ordinary crashes, illegal instructions, syscall defects, and compatibility failures are not security reports. Report them through the repository's [GitHub issues](https://github.com/xalrk/termios/issues), with the source revision, the iOS version and device, the rootfs, the reproduction command, the exit status, and relevant diagnostics.

Termios is an independent project. Do not send reports about Termios to the ios-linuxkit or iSH maintainers. If you have confirmed the same problem in one of those projects, each maintains its own policy and contacts.
