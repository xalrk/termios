# First session on a device

TermiOS has been built and tested only in CI, without an iPhone or iPad. This
checklist is for the first session on a real device. It takes about 45
minutes: half an hour for the core steps, which matter most, then deeper
checks in order of how much they tell. Stop whenever time runs out; what was
done is still useful. Nothing here changes anything outside TermiOS except a
test file in a folder you pick and a shortcut you create.

What to have ready:

- an iPhone or iPad with iOS 15 or later, a passcode set, and SideStore or
  AltStore working on it;
- the `TermiOS-probe.ipa` artifact from the latest successful `IPA build`
  run (the probe variant lets the self-test check more);
- the Shortcuts app, and a few minutes with the phone charged above 30
  percent (the keep-alive lets go at 20 percent).

Write down the result of each step in the [table at the end](#results).

## Core steps (about 30 minutes)

### 1. Install and open (5 minutes)

1. Install `TermiOS-probe.ipa` with SideStore or AltStore.
2. Open TermiOS. Expected: a terminal with a welcome text and a prompt
   ending in `#` within a few seconds.
3. Type:

   ```sh
   termios version
   uname -m
   cat /etc/alpine-release
   ```

   Expected: `TermiOS VERSION (BUILD)`, then `aarch64`, then `3.24.2`.

If the terminal stays blank, note how long you waited, close the app from the
app switcher, open it again and note what happens. Then skip to step 4 and
report.

### 2. The automatic self-test (5 minutes)

```sh
termios selftest
```

It runs about two minutes of checks that need no one, then measures memory.
Leave TermiOS on screen and do not lock the phone. Expected: the paths of two
report files in the home directory, then a line such as `70 passed, 2 failed,
0 warnings, 4 skipped`. If the app closes during the run, open it
again and run `termios selftest --resume`: the report then names the check
that was running.

### 3. The guided self-test (15 minutes)

First create the shortcut it uses: in the Shortcuts app tap **+**, add the
action **Text** containing `ok`, then the action **Stop and Output** with that
text, and name the shortcut `TermiOS Self-Test`. Then:

```sh
termios selftest --interactive
```

Each step says what to do and then asks Yes, No or Skip in a dialog: a
dialog, a notification (allow notifications when asked), the share sheet, the
photo picker, the camera, the contacts picker, the document scanner, speech,
haptics, the torch, Face ID or the passcode, the shortcut, Safari and back, a
web preview, and the keep-alive. For the keep-alive step, lock the phone when
asked, wait about a minute, unlock it and return to TermiOS. Answer each
question as it happened; a No is as useful as a Yes.

### 4. Send the reports back (5 minutes)

At the end, the guided self-test offers to share the report. To share both
files at any time:

```sh
termios share ~/termios-selftest-*.txt ~/termios-selftest-*.json
```

Send them with the results table below. The reports contain the device model,
iOS version, signature details (including the signing team identifier) and
measurements; read the `.txt` file first if in doubt.

## Deeper checks (about 15 minutes, in this order)

Each group is independent. Run the commands exactly as written.

### Background (B, 8 minutes)

| Id | Do | Expected |
|---|---|---|
| B1 | `termios keepalive doctor` | `Protected: no.` and a note with a fix; exit status 1 (`echo $?`). |
| B2 | `termios keepalive on`, then `termios keepalive doctor` | `Protected: yes.` naming the silent audio session. |
| B3 | `termios keepalive gaps` (note the count), `while sleep 10; do date; done > /tmp/tick.log &`, then lock the phone for 5 minutes, unlock, open TermiOS, run `tail -n 40 /tmp/tick.log` and `termios keepalive gaps` again | One line every 10 seconds with no hole, and the same suspension count as before locking. |
| B4 | `termios notify --ask "Device day?" --option yes --option no --wait 300`, lock the phone, answer from the lock screen, unlock and look | The terminal printed `yes` or `no`, exit status 0. |
| B5 | `termios keepalive off; kill %1` | Keep-alive off, the tick loop stopped. |

### Files (F, 4 minutes)

| Id | Do | Expected |
|---|---|---|
| F1 | Settings (button on the key bar) > Mounts > **+**, pick a folder under On My iPhone, then `ls /mnt` | A directory with the folder's name. |
| F2 | `echo test > /mnt/NAME/termios-test.txt`, then open that folder in the Files app | `termios-test.txt` is there. Delete it afterwards. |
| F3 | In the Files app, share any small file and choose **Copy to TermiOS** (or Open in TermiOS); back in TermiOS run `ls ~/Inbox` | A notice at the top of TermiOS, and the file in `~/Inbox`. |
| F4 | `termios export /etc/alpine-release` and save it anywhere | A save picker; exit status 0. |

### Permissions (P, 3 minutes)

| Id | Do | Expected |
|---|---|---|
| P1 | `termios-permissions` | JSON with `"schema": 1` and `"storage": "defaults"`. |
| P2 | Settings > Permissions, turn on **Test Requests**; then `termios-permissions test open.web example.com` and tap **Deny** | A TermiOS consent prompt naming `example.com`; output with `"allowed": false`; exit status 5. |
| P3 | Repeat P2, tap **Allow Once** immediately as the window appears, then again after a second | The first tap does nothing; the second allows; exit status 0. |
| P4 | Settings > Permissions, turn **Safe Mode** on, then off | Turning it off asks for Face ID, Touch ID or the passcode. |
| P5 | Close TermiOS from the app switcher, open it, run `termios-permissions` | `"storage": "keychain"`, and safe mode off. |

## Optional extras (beyond 45 minutes)

### Terminal (T, 5 minutes)

| Id | Do | Expected |
|---|---|---|
| T1 | `sleep 100`, then tap ⌃ and type `c` | The sleep stops. |
| T2 | Touch and hold the scrolling key strip | The Key Bar editor opens. Add a key with label `ls` and `text:ls\n`; it runs `ls` when tapped. |
| T3 | Tap ✎, type `echo compose works`, tap **Send** | The command runs. |
| T4 | Tap ⧉ (or the **+** in the tab strip) | A second session; tabs appear. |
| T5 | `echo https://example.com`, touch and hold the link, choose **Open Link** | Safari opens the page. |
| T6 | With a hardware keyboard: ⌘T, ⌘F, ⌘E | New session, find bar, compose box. |
| T7 | Close TermiOS from the app switcher and open it again; then turn on Settings > Terminal > Restore Screens and repeat | First a hint, "Screens from the last run were not kept"; after turning the setting on, the previous screens return with a line starting "Previous session ended". |

### Longer background checks

- Battery: with keep-alive on in `audio` mode and the phone locked and idle
  for an hour, note the battery level before and after; repeat with
  `termios keepalive on location`.
- A phone call or an alarm during `audio` mode, then
  `termios keepalive status` and `cat /run/termios/gaps.log`.
- On iOS 26: `termios-busy run -- sleep 120` started with TermiOS on screen,
  then leave the app. Expected: a system progress view that ends with the job.
- `termios keepalive schedule refresh 15`, leave the phone for a few hours,
  then `grep refresh /run/termios/events.log`.
- After closing the app from the app switcher, open it and run
  `termios keepalive last-exit`.
- `termios notify --ask "Later?" --option yes`, note the printed id, close
  TermiOS from the app switcher, answer from the lock screen, open TermiOS and
  run `termios notify --collect ID`.

### Other features

- `termios install-ipa --via livecontainer --launch FILE.ipa` or
  `--via sidestore`, where LiveContainer or SideStore is installed; the
  install-link formats come from reading those apps' source.
- Building an app in the guest, as in
  [Web apps and iOS apps](manual/web-and-apps.md#building-small-ios-apps-in-the-guest),
  with the time each step took.
- `termios preview http://` followed by a public IP address serving plain
  HTTP: whether iOS allows it.
- iCloud Drive and a USB drive mounted as in F1, with `git status` in a
  repository there.

## Results

Copy this table into the message with the reports. Result: pass, fail, skip,
or a short note.

| Id | Result | Note |
|---|---|---|
| 1 install and open | | |
| 2 self-test | | Passed, failed, warnings, skipped: |
| 3 guided self-test | | |
| B1 | | |
| B2 | | |
| B3 | | |
| B4 | | |
| F1 | | |
| F2 | | |
| F3 | | |
| F4 | | |
| P1 | | |
| P2 | | |
| P3 | | |
| P4 | | |
| P5 | | |
| T1 to T7 | | |
| Extras | | |

Device model and iOS version:

Installer used (SideStore or AltStore) and Apple ID type (free or paid):
