# Security model

Termios runs Linux-compatible guest code inside one application process. The outer iOS sandbox is the security boundary; guest users, permissions and memory mappings do not isolate hostile code from the host application.

The runtime contains a large C and AArch64 assembly codebase. Memory corruption, permission-check gaps and thread-safety defects are correctness bugs unless they cross the outer sandbox or trigger host-side effects without user consent. Do not use the runtime as a secure container or expose it directly to untrusted workloads.

Host integrations widen guest access:

- realfs and fakefs bind mounts expose selected host-sandbox paths;
- native offload handlers receive guest-controlled arguments and execute as host code;
- spawned native mappings execute host programs outside instruction emulation.

Guest commands and the `/dev/clipboard` and `/dev/location` devices reach phone features only through a native permission broker outside the guest, which the guest can neither read nor change. Depending on the setting for each capability, the broker allows a request, refuses it, or asks the user in a native consent prompt shown by the app, never in the terminal. The broker limits what the documented commands do; it does not confine code that exploits a runtime defect ([guest permission policy](docs/GUEST_POLICY.md)).

Inside the guest, a system set up on the first launch keeps everyday work as a normal user, and `sudo` is how a command becomes `root`. The step to `root` is taken by the app, never by a guest program: `/usr/local/bin/sudo` is a native handler that runs in the task that executed it, asks the broker for the `admin` capability (the consent prompt shows the exact command, then Face ID, Touch ID or the device passcode), and only on approval gives that task the ids of `root` and executes the command in it, in secure mode (`AT_SECURE`) with a reset environment. There is no setuid helper and no message to forge, no level allows it without a prompt, and nothing in the guest can change the setting. A traced task, or one with `no_new_privs`, is refused, and a failed exec ends the task instead of returning to the caller with raised ids. The kernel also starts setuid programs (such as `doas`, the password fallback) in secure mode and never raises ids for a script or a traced task. This separates guest users from each other only as far as the emulated kernel is correct: a runtime defect can cross it, as stated above. An approved command gets the caller's terminal and open files, as with any `sudo`, so the prompt is to be approved only for a command the user just typed ([Users and administrator commands](docs/manual/linux.md#users-and-administrator-commands)).

Validate paths, arguments and data at each integration boundary. Cooperative
offload's retained guest VFS and exclusive-output example improve correctness,
but do not confine hostile host code. Fakefs guest mode bits do not create a
separate host-user security boundary. Partial output may remain after failure or
cancellation; callers must not treat it as a committed result. Read
[offload contracts](docs/NATIVE_OFFLOAD.md) before registering a handler. AOT artifact
manifests detect file changes but provide no signature or archive sandbox. Use
trusted archives, verify separately supplied checksums and run native import/build
tools with normal user privileges.

Limits a user should know before relying on the app:

- Guest servers are reachable from other apps on the phone through loopback.
  Reaching them from other devices needs **Allow servers on the local
  network** (`net.listen`), off by default; a server that was already
  listening when it is turned off keeps listening until it restarts, and
  native programs' own sockets are not covered.
- In developer mode, **Terminal Page from the Guest** loads the page that
  draws the terminal from a folder any guest program can change; that page
  sees all terminal output and can type into the shell.
- `navigator.geolocation` is removed from pages in `termios web` and
  `termios preview` by a script, on a best-effort basis: a frame WebKit runs
  no script in can still reach it, behind WebKit's own prompt.

More limits are listed in [Limitations](docs/LIMITATIONS.md#the-termios-app).

## Reporting a vulnerability

Report security problems privately through GitHub: open this repository's **Security** tab and choose **Report a vulnerability**, or go to <https://github.com/xalrk/termios/security/advisories/new>. The report stays visible only to the maintainers until an advisory is published.

A report is a security problem when guest code crosses the outer iOS sandbox, or triggers a host-side effect without the user's consent. Include the source revision, the iOS version and device, the rootfs, the steps to reproduce it and what an attacker gains. Do not put exploit details, credentials or private user data anywhere public.

Ordinary crashes, illegal instructions, syscall defects and compatibility failures are not security reports. Report them through the repository's [GitHub issues](https://github.com/xalrk/termios/issues), with the source revision, the iOS version and device, the rootfs, the reproduction command, the exit status and relevant diagnostics.

Termios is an independent project. Do not send reports about Termios to the ios-linuxkit or iSH maintainers. If you have confirmed the same problem in one of those projects, each maintains its own policy and contacts.
