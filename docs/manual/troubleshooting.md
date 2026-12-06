# Self-test and troubleshooting

Part of the [Termios manual](README.md). [Self-test](../SELFTEST.md) is the
reference for the report format. The self-test runs on Linux in CI as far as
it can without a phone; its results on a device are what it exists to find
out.

## The self-test

```sh
termios selftest                  # every check that needs no person, about two minutes
termios selftest --interactive    # guided checks: dialogs, camera, Shortcuts, locking the phone...
termios selftest --resume         # continue a run that stopped
termios selftest --quick          # skip the memory measurements and benchmarks
```

`termios doctor` is another name for `termios selftest`. Each check runs in
its own process with a time limit, so a check that hangs or crashes costs
only that check. The report is written to two files in the home directory,
`~/termios-selftest-RUN.txt` for reading and `~/termios-selftest-RUN.json`
for comparing, where `RUN` is the start time. Each check is `PASS`, `FAIL`,
`WARN` (a problem that does not mean Termios is broken, such as no network),
`SKIP` or `INFO` (a measurement).

To report a problem, send both report files; `termios share
~/termios-selftest-*.txt ~/termios-selftest-*.json` opens the share sheet
with them, and the guided run offers the same at its end. The reports
contain the device model, iOS version, the app's signature details
(including the signing team identifier) and measurements, and no files from
the guest. [First session on a device](../DEVICE_DAY.md)
is the full checklist for a new phone or build.

## When something fails

### A `termios` command

| Symptom | Cause and fix |
|---|---|
| Exit status 3, "Termios is not in the foreground" | The command shows something on screen. Run it with Termios open; in scripts, retry later. |
| Exit status 6 | Another command's sheet or alert is open. Close it, or wait for that command. |
| Exit status 4 | Nobody answered within the time limit (600 seconds by default; `-T` changes it). |
| "the command provided by the app is unavailable", or status 127 | The app did not handle the command. `NO_OFFLOAD=1` in the environment turns the commands off; otherwise run `termios selftest` and report the `commands.*` and `policy.*` results. |
| A different program runs | Only `/usr/local/bin/termios` (and the other names in `/usr/local/bin`) reach the app. Check `command -v termios`. |
| `cat /dev/location` says "Permission denied" | Run `termios keepalive location-data on` and confirm in Termios. It is off at every launch. |
| A Shortcut returns nothing | The shortcut has to end with an action that outputs text, such as **Stop and Output**. |
| `termios web` steps time out | The page runs only while Termios is on screen. |

### Background work

| Symptom | Cause and fix |
|---|---|
| Programs pause when the phone locks | Run `termios keepalive doctor`; it names what is missing. |
| Keep-alive stops by itself | It lets go at 20 percent battery or when the phone is hot; `termios keepalive status` says so. |
| No notification when a busy job ends | Notifications were not allowed. Run `termios notify test` once and allow them, or turn them on for Termios in the iOS Settings app. |
| `termios keepalive on location` exits 1 | Location permission was denied; allow it in the iOS Settings app, or use the `audio` mode. |
| Continued processing is unavailable | It needs iOS 26, and does not work when AltStore installed the app. |
| Termios restarted and the programs are gone | iOS ended the app. `termios keepalive last-exit` gives the likely reason; for memory, see `termios keepalive memory`. |

### Files

| Symptom | Cause and fix |
|---|---|
| A mount shows an error | The folder cannot be reached, for example a disconnected drive. Run `termios mounts refresh`. |
| Files from iCloud Drive are missing or empty | Download them in the Files app first (**Download** or **Keep Downloaded**). |
| Read-only file system (`EROFS`) | The folder was mounted with `--ro`. Remove the mount and mount it again without it. |
| `mv` copies instead of renaming | Moving between a mount and the guest filesystem crosses volumes (`EXDEV`); this is expected. |
| An editor's changes to a mounted file do not reach the original | The editor saves by replacing the file. Mount the containing folder instead of the file. |
| Other apps show every file as changed in a Git repository | Set `git config core.fileMode false` and avoid symbolic links in shared repositories. |

### The app

| Symptom | Cause and fix |
|---|---|
| Termios does not open after a week | The free signature expired. Refresh it in SideStore or AltStore; the files are kept. |
| Termios closed by itself while a program ran | If the app ended on an error in its own code, Settings shows a **Last Fault** row under Send Feedback, with the time and one line. **Copy** puts both on the clipboard for a bug report; **Clear** empties the record. The line names addresses in the app, so it is kept where Linux programs cannot read it and is never part of `termios info`. |
| The terminal does not start after changing Launch cmd or Boot cmd | Turn on **Recovery Mode** for Termios in the iOS Settings app, open Termios, fix the command, then turn Recovery Mode off. |
| The terminal went blank and reloaded | iOS ended the terminal's web view; Termios reloads it and replays the last output. Programs keep running. |
| `ip addr` prints nothing | Interface listing is not available in the app; use `termios network`. |
| `/run/termios` is empty | OpenRC (or another program) mounted a new `/run` over it. |
| A change to one of Termios's own guest scripts was undone at launch, or a line says edited Termios files were restored | Termios puts its bundled copies back when its manifest is newer, and once after developer mode is turned off. To keep such changes while working on Termios, turn on [developer mode](../DEVELOPER_MODE.md). |
| The terminal page from the guest is broken, or a line says it did not load | Tap the **DEV** marker and choose **Use the Bundled Terminal Page**, or tap that row in Settings > Permissions ([developer mode](../DEVELOPER_MODE.md#when-the-page-does-not-load)). |
| Everything is broken | Settings > Reset Rootfs replaces the Linux system with a fresh one. Everything in the guest is lost, so export it first in Settings > Filesystems if it still starts. |

## Limits and known problems

- Not yet verified on a device. Termios builds and its Linux side is tested
  in CI, but nothing has been run on an iPhone or iPad yet.
- No release has been published; the app is built from source or the
  workflow's artifacts.
- Speed: everything runs on an interpreter, many times slower than
  native code on the same processor in measurements on Linux (14 to 30
  times, depending on the work).
- Linux features that are absent or incomplete: kernel modules, namespaces
  and containers, cgroups, systemd, GPU and USB access, `io_uring`, a
  graphical desktop, and many less common system calls
  ([Limitations](../LIMITATIONS.md#linux-facilities)).
- Only 64-bit ARM (`aarch64`) programs run.
- Background running depends on mechanisms iOS offers for other purposes and
  can change with any iOS update.
- Caps Lock can be remapped only system-wide, in the iOS Settings app.
- Restoring sessions restores their screens, not the programs or the working
  directory.
- The security boundary is the iOS app sandbox, not Termios: a Linux
  program that exploits a bug in the interpreter runs with the app's rights
  ([SECURITY.md](../../SECURITY.md)).
