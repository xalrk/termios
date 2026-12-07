# First session on a device

Termios has been built and tested only in CI, on Linux runners and in the iOS
simulator, without an iPhone or iPad. This checklist is for the first session
on a real device. Every check says what to do, what should happen, and what to
note when something else happens; the [form at the end](#what-to-send-back)
collects the results, so that problems can be fixed without a second session.

| Part | Time | Needs |
|---|---|---|
| [1. Install](#1-install) | 15 to 30 minutes | a computer, once |
| [2. First launch and the self-test](#2-first-launch-and-the-self-test) | 30 minutes | the Shortcuts app |
| [3. Permissions](#3-permissions) | 30 minutes | a passcode on the device; a second device on the same Wi-Fi |
| [4. Background](#4-background) | 30 minutes, plus an hour locked | the battery above 30 percent |
| [5. Files](#5-files) to [10. Terminal](#10-terminal) | 2 to 3 hours | sample photos and videos, network; a computer on the same Wi-Fi with an SSH client; a MIDI instrument, if one is at hand |
| [11. Kernel and memory](#11-kernel-and-memory) | 1 hour | network; a few hundred MiB for a compiler |
| [12. Network policy](#12-network-policy-with-a-loopback-vpn) | 5 minutes | a loopback VPN app, if one is installed |
| [13. Speed and memory](#13-speed-and-memory) | 1 hour | network; about 40 MB for the JIT lane |
| [14. Guest tools installed by hand](#14-guest-tools-installed-by-hand) | optional | network |

Parts 1 to 4 matter most; stop whenever time runs out, since what was done is
still useful. The checks in [11](#11-kernel-and-memory) that fill memory can
end the app, so they come last in that part.

Write results as pass, fail, skip, or a short note, with the exact error
message. When something looks wrong, take a screenshot (side button and
volume up). Commands in this guide are typed in Termios unless the step says
otherwise; long blocks can be copied from this page and pasted with the Paste
key, then **Paste** at the question about several lines.

## Before you start

- An iPhone or iPad with iOS or iPadOS 15 or later and a passcode. The
  Shortcuts actions need iOS 16; continued processing in the background needs
  iOS 26. Note the exact version: Settings > General > About.
- Wi-Fi, a charger, and the battery above 30 percent (the keep-alive lets go
  at 20 percent).
- The `Termios-probe.ipa` artifact from the latest successful `IPA build` run.
  It is the app with a diagnostic program, `native-probe`, which lets the
  self-test check more. Note the commit the run built (the run page shows it):
  [part 11](#11-kernel-and-memory) fetches test sources from that commit.
- For [part 8](#8-photos-text-dialogs-sound-and-midi): in Photos, a HEIC photo taken with
  location on, a Live Photo, a 4K video with location, a portrait-orientation
  photo, an animated GIF, a WebP image and, from a Pro iPhone, a ProRAW DNG.
  Skip what is not at hand.
- For [part 8](#8-photos-text-dialogs-sound-and-midi), also a screenshot with
  some text on it, and a MIDI instrument connected to the phone: over USB, or
  over Bluetooth after connecting it in an app that pairs instruments, such
  as GarageBand. For the Bluetooth checks, a Bluetooth LE device if one is at
  hand: a heart-rate strap, a sensor, or a board running a Nordic UART
  example.
- For [part 5](#5-files) and [part 10](#10-terminal), a computer on the same
  Wi-Fi with an SSH client and its public key (`~/.ssh/id_ed25519.pub`); for
  the `sshfs` check it must also accept SSH logins (on a Mac, Remote Login
  in System Settings > General > Sharing).
- An idle hour for the locked-phone check in [part 4](#4-background).
- Leave Settings > Permissions as installed until a check changes it: the
  checks assume the defaults, such as **Allow servers on the local network**
  and **Allow Shortcuts to queue jobs** off and developer mode off.

## 1. Install

Termios is not in the App Store or TestFlight, and no release has been
published. The build is installed by a tool that signs it with your own Apple
ID, as the [README](../README.md#installing) describes:

- **SideStore**, either on its own or the SideStore built into LiveContainer,
  or **AltStore**: in **My Apps**, tap **+** and pick the `.ipa` from Files
  ([Installing](INSTALLING.md#install-from-a-release) has the same steps for
  release packages);
- **Xcode** with your own development team, on a Mac
  ([iOS application](IOS_APPLICATION.md));
- another tool on a computer that signs an `.ipa` with an Apple ID and
  installs it over USB.

Install Termios as an app of its own, not as a guest app inside LiveContainer.
LiveContainer runs guest apps in its own process with its own entitlements,
so Termios's background modes, URL scheme, document types, app group and
Keychain scope would be LiveContainer's, and the results would describe
LiveContainer.

With an Apple ID without a paid membership (Apple's
[membership comparison](https://developer.apple.com/support/compare-memberships/)):

- the signature lasts 7 days, after which the app does not open until it is
  refreshed; its files are kept;
- 3 apps signed this way can be installed per device, the installer included;
- 10 App IDs can be registered in 7 days; Termios needs one, since it has no
  app extensions.

| Id | Do | Expected |
|---|---|---|
| I1 | Install `Termios-probe.ipa` with the tool chosen above. | The Termios icon on the Home Screen. Note the tool, its version and the Apple ID type (free or paid). If the tool reports an entitlement or App ID error, note it word for word. |
| I2 | Settings > General > VPN & Device Management: under Developer App, tap the Apple ID, then **Trust** (on iOS 18 and later, **Allow & Restart**), and enter the passcode. | Termios no longer reports "Untrusted Developer". |
| I3 | iOS 16 and later: Settings > Privacy & Security > Developer Mode, switch it on, tap **Restart**; after the restart, tap **Enable** and enter the passcode ([Apple's steps](https://developer.apple.com/documentation/xcode/enabling-developer-mode-on-a-device)). | The switch stays on. Apple shows it only after the device has been paired with a development tool, so it may appear only after the first install. |

### The loopback VPN and the pairing file

SideStore refreshes apps on the device through a VPN app that loops back to
the device itself (its documentation names LocalDevVPN). While that VPN is on,
the device's own services, which a computer uses after it is trusted, can be
reached at 10.7.0.1. SideStore uses a pairing file, made by a computer the
device trusts, to talk to them. Treat the pairing file as a key to the device:
whoever holds it and can reach those services can do what a trusted computer
can. Never copy it into the Termios guest. Termios refuses guest connections
to those services; [part 12](#12-network-policy-with-a-loopback-vpn) checks
that.

## 2. First launch and the self-test

| Id | Do | Expected |
|---|---|---|
| L1 | Look at the Home Screen icon in light, dark and tinted mode (iOS 18 and later): touch and hold the Home Screen, **Edit** > **Customize**, then each of **Light**, **Dark** and **Tinted**. | A monochrome "T_" mark in each; the dark and tinted variants are drawn for those modes. A screenshot of each. |
| L2 | Open Termios and time how long until the prompt. | The first launch unpacks Alpine Linux, then a welcome text and a prompt ending in `#`. Note the seconds; open it a second time from the app switcher and note those too. |
| L3 | Type `termios version`, `uname -m`, `cat /etc/alpine-release` and `tty`. | `Termios VERSION (Build N)`, then `aarch64`, `3.24.2`, and `/dev/pts/0` or another `/dev/pts/` name. |
| L4 | Tap the Settings button on the key bar. | At the top the Termios wordmark (dark ink on a light screen, light ink on a dark one; switch the system appearance to see both) and "Termios VERSION (Build N)", the same as L3. Further down a **Built On** section with rows for ios-linuxkit and iSH. |
| L5 | In Settings, look under **Send Feedback**; repeat after any check that ended the app. | No **Last Fault** row: it appears only after the app ended on an error in its own code. If it is there, note its time and line (**Copy** puts both on the clipboard), then tap **Clear**: the row goes away. |

If the terminal stays blank, note how long you waited, close the app from the
app switcher, open it again and note what happens, including a **Last Fault**
row in Settings (L5). Then go to [2.4](#24-send-the-report) and send what
there is.

### 2.1 The quick self-test

```sh
termios selftest --quick
```

It skips the memory measurements and benchmarks; note how long it takes.
Leave Termios on screen and do not lock the device. At the end it prints the
paths of two report files in the home directory and a summary such as
`70 passed, 2 failed, 0 warnings, 4 skipped`. If the app closes during the
run, open it again and run `termios selftest --resume`: the report then names
the check that was running.

### 2.2 The full self-test

```sh
termios selftest
```

About two minutes of checks, then the two memory ceiling measurements, which
allocate until less than 96 MiB would remain. The run is a pass when there are
no `FAIL` lines other than the ones below; `WARN` and `SKIP` lines carry a
reason. To list the failures:

```sh
grep '^FAIL' ~/termios-selftest-*.txt
```

What to expect on a device, where the simulator could not tell:

| Check | Expected on a device |
|---|---|
| `signature.*` | A signature with your team identifier; the app group (renamed by the installer, usually with the team identifier added) is entitled and its container resolves. The simulator has no app group, so this has never passed anywhere. |
| `signature.*` memory entitlements | With a free Apple ID the increased-memory-limit and extended-virtual-addressing entitlements are probably absent. Note what the report says. |
| `commands.sensor`, `compat.battery-status` | Pass. The simulator has no motion sensors or battery. |
| `state.*` | The data protection class of the root filesystems, notification and location authorisation as set so far. Note them. |
| `probe.*` | The probe's lines, including a file created by a bare name in the guest's working directory. They pass in the simulator; note any `FAIL`. |
| `commands.*` | Pass, including `termios dev status` printing `developer mode: off`. |
| `net.*` | Pass with network. |
| `memory.ceiling-*` | Two figures: how far anonymous and file-backed memory got. Note them; they are the first real numbers for this device. |

### 2.3 The guided self-test

First create the shortcut it uses: in the Shortcuts app tap **+**, add the
action **Text** containing `ok`, then the action **Stop and Output** with that
text, and name the shortcut `Termios Self-Test`. Then:

```sh
termios selftest --interactive
```

Each step says what to do and asks Yes, No or Skip in a dialog: a dialog, a
notification (allow notifications when asked), the share sheet, the photo
picker, the camera, the contacts picker, the document scanner, speech,
haptics, the torch, Face ID or the passcode, the shortcut, Safari and back, a
web preview, the clipboard and the keep-alive. For the keep-alive step, lock
the device when asked, wait about a minute, unlock it and return to Termios.
Answer each question as it happened; a No is as useful as a Yes.

### 2.4 Send the report

At the end, the guided self-test offers to share the report. At any time:

```sh
termios share ~/termios-selftest-*.txt ~/termios-selftest-*.json
```

or copy the files to the shared folder and send them from the Files app
(On My iPhone > Termios):

```sh
cp ~/termios-selftest-* /mnt/Termios/
```

The reports contain the device model, iOS version, signature details
(including the signing team identifier) and measurements, and no files from
the guest; read the `.txt` file first if in doubt.

### 2.5 What the simulator could not settle

The simulator job runs a separate script, `tests/sim/selftest.sh`, whose
stages are listed in [Self-test](SELFTEST.md#in-the-ios-simulator). In run
47670262238, on commit d5a2d5c4, none of its checks failed. These warned or
were skipped, because nobody answers prompts in the simulator or the hardware
is missing; the device checks named here cover them:

| Group | In the simulator | On the device |
|---|---|---|
| `cmd/keepalive-on` | The keep-alive request waits for an answer nobody gives. | B2. |
| `cmd/location` | `/dev/location` is refused while **Location data** is off, the default. | The `/dev/location` item under [more background checks](#4-background). |
| `doctor/state.data-protection` | The simulator reports no data protection class. | `state.*` in [2.2](#22-the-full-self-test). |
| `doctor/commands.sensor`, `compat.battery-status` | No motion sensors and no battery. | [2.2](#22-the-full-self-test). |
| `doctor/commands.clipboard` | The clipboard held text, so reading it would ask. | P11 and C1. |
| `web/web-open-public-session`, `web/web-goto-public`, `doctor/web.loopback-rule` | The prompt for a public host waits for a tap nobody gives. | P23. |
| `notify/notify` | The notification permission alert is never answered. | B4 and [2.3](#23-the-guided-self-test). |

Two things the simulator checks may differ on a device, where background
transfers run in a system service and WebKit has the device's memory:

| Id | Do | Expected |
|---|---|---|
| D1 | `mkdir -p ~/dl && cd ~/dl && echo hello > index.html && termios serve &`, then `termios download -o got.html http://127.0.0.1:8000/` and `cmp got.html index.html && echo same`; then `termios download -o ex.html https://example.com/`; `kill %1` | `same`, and the public download finishes with HTTP status 200 (allow the download prompts). A failure: the loopback download times out; note the message. |
| D2 | `cd ~/dl && termios serve &`, `termios web open --headless http://127.0.0.1:8000/`, `termios web eval 'document.body.style.height="20000px";1'`, `termios web snapshot --full-page tall.png`, `termios web close`, `kill %1` | Exit 0 and a height of at most 16,384 pixels in the printed size. Note the size and the time. A failure: a larger size, an error, or the app ending. |

## 3. Permissions

Linux programs reach the device through a permission policy kept outside the
guest ([Permissions and safe mode](manual/permissions.md)). Run these checks
before giving the guest any account, token or key.

| Id | Do | Expected |
|---|---|---|
| P1 | `termios permissions` | JSON with `"schema": 1` and `"storage": "defaults"`. |
| P2 | Settings > Permissions, turn on **Test Requests**; then `termios permissions test open.web example.com` and tap **Deny** | A Termios consent prompt naming `example.com`; output with `"allowed": false`; exit status 5 (`echo $?`). |
| P3 | Repeat P2, tap **Allow Once** immediately as the window appears, then again after a second | The first tap does nothing (the buttons ignore taps for 600 milliseconds); the second allows; exit status 0. |
| P4 | Settings > Permissions, turn **Safe Mode** on, then off | Turning it off asks for Face ID, Touch ID or the passcode. |
| P5 | Close Termios from the app switcher, open it, run `termios permissions` | `"storage": "keychain"`, and safe mode off. |
| P6 | Settings > Permissions > **Allow Shortcuts to run commands**: set it to **Always**, then back to **Off** | Raising it asks for confirmation, then Face ID, Touch ID or the passcode; lowering asks nothing. `termios permissions` shows `shortcuts.run` at each level. |
| P7 | The same with **Allow Shortcuts to run commands while the phone is locked** | The same: raising authenticates, lowering does not. Leave both Off for now. |
| P8 | `termios pick ~/p8` and pick any photo; Settings > Permissions > **Image recognition** to **Off**; `termios convert-image ~/p8/* ~/p8.jpg; echo $?`; set it back to **Always** and repeat | Exit status 5 while Off, without a prompt; 0 once back. |
| P9 | Settings > Permissions > **Preview local pages** to **Off**; `printf 'a\n' > a; printf 'b\n' > b; diff -u a b \| termios diff -; echo $?`; set it back | Exit status 5 while Off; with it back on, a diff sheet. |
| P10 | `termios pick ~/` | The system photo picker opens with no Termios prompt first (Photos is `always`: the picker is the consent). Cancel: exit status 1. |
| P11 | Copy some text in another app, then `termios clipboard types` | A Termios consent prompt for **Read the clipboard** (at `session`); after **Allow All Programs for Now**, `text/plain;charset=utf-8` and `text/plain`. Note whether iOS also shows its own paste prompt. |
| P12 | Turn **Safe Mode** on, close Termios from the app switcher, open it, run `ls -la /mnt/Termios`, `termios mounts refresh`, `termios info`; then turn safe mode off and relaunch | In safe mode `/mnt/Termios` is an empty directory, `termios mounts refresh` mounts nothing, and only `info` (and `haptic`) are allowed. After safe mode is off and a relaunch, the shared folder is back. |
| P13 | With **Test Requests** on: start `termios permissions test open.web example.com` while the on-screen keyboard is up; then again and press Return, then Escape, on a hardware keyboard if one is at hand; then again, open Control Center as the prompt appears, close it and tap **Allow Once** at once | The prompt sits above the keyboard and is readable; Return and Escape both deny; after Control Center the first tap within 600 milliseconds does nothing. |
| P14 | Settings > Permissions > Activity | The requests above, with time, capability, target, decision and program name. |
| P15 | `termios preview -w 1 https://maps.apple.com/` and tap **Allow All Programs for Now**; then `cd /tmp && python3 -m http.server 8000 &` and `termios preview -e "location.href='https://maps.apple.com/?q=Paris'" -w 3 http://127.0.0.1:8000/`; `kill %1` | Maps does not open: the page loads in the preview sheet (`final_url` is the Maps address). Before the fix, Maps opened. |
| P16 | After P11, run `termios clipboard types` again (no prompt); switch to another app for a moment, come back and run it again | The second run asks again: a session answer ends when Termios goes to the background. |
| P17 | Switch to another app and back, so that no answer from P16 is in force; run `termios clipboard types; echo $?` and tap **Deny for Now**; run it again at once; then Settings > Permissions > Activity; then switch to another app, come back and run it a third time | The prompt shows **Deny for Now** with a note that it covers every program until Termios goes to the background or 15 minutes pass. Both runs exit 5, the second at once and without a prompt. The activity list has the answer and one refused request, not one per run. The third run shows the prompt again. A failure: a prompt on the second run, another status, or no prompt on the third. |
| P18 | Optional, 16 minutes: Settings > Keep Screen Turned On; `termios clipboard types` and **Allow All Programs for Now**; leave Termios on screen without typing for 16 minutes, then run it again | The last run asks again: a session answer ends after 15 minutes without use. |

Linux servers and the network:

```sh
apk add jq python3
WIFI=$(termios network | jq -r '.interfaces.en0.addresses[] | select(.family == "ipv4") | .address'); echo "$WIFI"
cd /tmp && python3 -m http.server 8000 &
sleep 5; wget -q -O /dev/null http://127.0.0.1:8000/ && echo "loopback ok"
dmesg | grep NETPOLICY | tail -n 3
```

| Id | Do | Expected |
|---|---|---|
| P19 | The block above, then `termios permissions \| jq '.capabilities["net.listen"].level'`; on the second device, open `http://ADDRESS:8000/` with the printed address | The phone's Wi-Fi address, `loopback ok`, a `NETPOLICY narrowed ... (net.listen)` line and `"off"`. The second device gets no page (connection refused or a time-out). A failure: the page loads on the second device. |
| P20 | `python3 -c "import socket; socket.socket().bind(('$WIFI', 8001))"`; then Settings > Permissions > Activity; `kill %1` | `PermissionError: [Errno 13] Permission denied`, and the refusal in the activity list and as `NETPOLICY refused ... (net.listen)` in `dmesg`. |
| P21 | `termios serve -a; echo $?`, then `termios sshd setup --listen wifi -y; echo $?` | Each stops at once with one line naming **Allow servers on the local network** (`net.listen`) and `termios permissions open`: `serve` with status 5, `sshd setup` with status 1, before installing anything. |
| P22 | Settings > Permissions > **Allow servers on the local network**: turn it on; `termios serve -a ~/dl &` (D1 made the folder); open `http://ADDRESS:8000/` on the second device; turn the setting off; `wait %1; echo $?` | Turning it on asks for a confirmation, then Face ID, Touch ID or the passcode. The second device shows `hello`. Within a second of turning it off `serve` prints that it stopped because the setting was turned off, and the status is 5. Leave the setting off. |
| P23 | `termios web open --headless https://example.com/` and tap **Allow Once**; `termios web text h1` twice, answering **Allow Once**, then **Allow All Programs for Now**; `termios web text h1` once more; `termios web close` | A prompt for `example.com` at `open` and at each of the first two `text` commands, none at the last; the text is `Example Domain`. A failure: a `text` command that runs without a prompt after **Allow Once**. |
| P24 | `cd ~ && termios serve &`; `termios web open --persistent --headless http://127.0.0.1:8000/; echo $?`; `termios preview -e 'typeof navigator.geolocation' http://127.0.0.1:8000/`; `kill %1` | `open --persistent` is refused without a prompt, with a message naming `web.persistent` (off by default). The preview's result is `"undefined"` while **Location data** is off, its default. |
| P25 | `mkdir -p /mnt/x; mount -t ios x /mnt/x; echo $?; mount -t ios-unsafe x /mnt/x; echo $?` | Both fail with "Operation not permitted" and no folder picker appears. |

Developer mode:

| Id | Do | Expected |
|---|---|---|
| P26 | `termios dev status`; `termios dev diff motd; echo $?`; look at the terminal's top right corner | `developer mode: off`; the second prints that developer mode is off and exits 1; no **DEV** marker. |
| P27 | Settings > Permissions > **Developer Mode**: turn it on; then `echo '# device day' >> /etc/motd` and `termios dev status` | Turning it on asks for a confirmation, then Face ID, Touch ID or the passcode. An orange **DEV** marker in the top right corner of every terminal. `status` lists `/etc/motd` as `edited`. |
| P28 | Optional: `termios dev frontend init`, then turn on **Terminal Page from the Guest**; then tap the **DEV** marker and choose **Use the Bundled Terminal Page** | The terminals reload; the marker reads **DEV · PAGE FROM GUEST**. After the choice the marker reads **DEV** and the terminal works as before. |
| P29 | Turn **Developer Mode** off, close Termios from the app switcher, open it; `tail -n 1 /etc/motd`; `termios dev status` | A line on the terminal screen says how many edited files were restored; the last line of `/etc/motd` is no longer `# device day`; `developer mode: off`; no marker. |

Only if the app is reinstalled later under a different Apple ID: run
`termios permissions` and note whether the policy returned to the defaults
(the Keychain item belongs to the old team) and whether safe mode is on.

## 4. Background

| Id | Do | Expected |
|---|---|---|
| B1 | `termios keepalive doctor` | `Protected: no.` and a note with a fix; exit status 1. |
| B2 | `termios keepalive on`, then `termios keepalive doctor` | `Protected: yes.` naming the silent audio session. |
| B3 | `termios keepalive gaps` (note the count), `while sleep 10; do date; done > /tmp/tick.log &`, then lock the device for 5 minutes, unlock, open Termios, run `tail -n 40 /tmp/tick.log` and `termios keepalive gaps` again | One line every 10 seconds with no hole, and the same suspension count as before locking. |
| B4 | `termios notify --ask "Device day?" --option yes --option no --wait 300`, lock the device, answer from the lock screen, unlock and look | The terminal printed `yes` or `no`, exit status 0. |
| B5 | `termios keepalive off; kill %1` | Keep-alive off, the tick loop stopped. |
| B6 | The hour: see below. | |

B6, one hour locked. Note the battery level, then:

```sh
termios keepalive on
termios keepalive gaps > /tmp/gaps-before.txt
while sleep 10; do date +%s; done > /tmp/tick.log &
while sleep 60; do
  if wget -q -O /dev/null https://example.com; then echo "$(date) net ok"; else echo "$(date) net failed"; fi
done > /tmp/net.log &
```

Lock the device and leave it for an hour. Then unlock, open Termios and run:

```sh
termios keepalive status
termios keepalive gaps
awk 'NR > 1 && $1 - p > 15 { print "gap of " $1 - p " s at " p } { p = $1 } END { print NR " ticks" }' /tmp/tick.log
tail -n 5 /tmp/net.log; grep -c failed /tmp/net.log
tail -n 20 /run/termios/events.log
kill %1 %2; termios keepalive off
```

Expected: about 360 ticks, no gap lines, no new suspensions, every network line `net ok`.
Note the battery level, anything that stopped (the tick loop, the network
loop, the keep-alive itself, as `termios keepalive status` reports), and the
time of the first gap if there is one.

More background checks, if there is time:

- `termios keepalive on location`, the same hour, for the battery difference.
- A phone call or an alarm during `audio` mode, then `termios keepalive status`
  and `cat /run/termios/gaps.log`.
- On iOS 26: `termios busy run -- sleep 120` started with Termios on screen,
  then leave the app. Expected: a system progress view that ends with the job.
- `termios keepalive schedule refresh 15`, leave the device for a few hours,
  then `grep refresh /run/termios/events.log`.
- `termios notify --ask "Later?" --option yes`, note the printed id, close
  Termios from the app switcher, answer from the lock screen, open Termios and
  run `termios notify --collect ID`.
- After closing the app from the app switcher, open it and run
  `termios keepalive last-exit`.
- `/dev/location`: set Settings > Permissions > **Location data** to
  **Session** (it asks for authentication), run
  `termios keepalive location-data on` and confirm, then
  `head -n 1 /dev/location`. Expected: one line with the position; with
  **Location data** off, "Permission denied".

### Kept programs and the job spool

`termios keep` needs tmux, and the job tools need Python; the tools
themselves are installed with the app:

```sh
apk add tmux python3
mkdir -p ~/keepdemo && cd ~/keepdemo
```

| Id | Do | Expected |
|---|---|---|
| B7 | `termios keep demo --resume 'top -d 2' -- top`; detach with ⌃ then `b`, then `d`; `termios keep list` | `top` runs in the terminal, with the detach keys in the status line; after detaching, the shell is back and `list` shows `demo` as `alive`. `termios keep demo` attaches again at once. |
| B8 | Detach, close Termios from the app switcher, open it; open a second session with ⧉; in the first, `termios keep demo` | The first shell prints `kept: demo was stopped (/root/keepdemo). Resume with: termios keep demo`; the second shell prints nothing. `termios keep demo` prints that `demo` was running `top` in `/root/keepdemo` with the time last seen, continues with `top -d 2` and attaches. |
| B9 | Detach; `termios keep auto on`; close Termios from the app switcher and open it | The first shell says that auto resume is on and attaches to `top -d 2` by itself. Then detach, and run `termios keep auto off`, `termios keep stop demo` and `termios keep forget demo`. |
| B10 | `termios service add jobd -- /usr/local/bin/termios-jobd`, `termios service start jobd`, `termios job doctor`, then `termios job add -- echo spooled` and `termios job list` | The doctor passes and the job runs. Note the time each command takes. |
| B11 | `termios service enable jobd`, `grep termios-service /etc/inittab`; close Termios from the app switcher, open it and run `termios service status jobd; echo $?` | The inittab line is there once; after the restart the daemon runs (status 0) without a command typed. |

## 5. Files

| Id | Do | Expected |
|---|---|---|
| F1 | Files app > On My iPhone (On My iPad) > Termios; then `ls -la /mnt/Termios ~/Termios` | The folder exists with `README.txt`; `~/Termios` is a link to `/mnt/Termios`. |
| F2 | In the Files app, copy any small file into that folder (long-press > Copy, then Paste there), then `ls -l /mnt/Termios` | The file is there at once, with mode `644`. |
| F3 | `echo from-guest > /mnt/Termios/from-guest.txt`, then look in the Files app | `from-guest.txt` is there (pull down to refresh if not) and opens with that text. |
| F4 | Settings > Mounts, the **Termios** row: switch Read-only on; `touch /mnt/Termios/x`; switch it off | `touch` fails with "Read-only file system"; the row cannot be removed by swiping. |
| F5 | Settings > Mounts > **+**, pick a folder under On My iPhone, then `termios mounts` and `ls /mnt` | A directory with the folder's name, listed by `termios mounts` with no error. |
| F6 | In the Files app, share any small file and choose **Copy to Termios** (or Open in Termios); back in Termios run `ls ~/Inbox` | A notice at the top of Termios naming the path, and the file in `~/Inbox`. Tapping the notice copies the path. |
| F7 | `termios export /etc/alpine-release` and save it anywhere | A save picker; exit status 0. |
| F8 | `apk add ripgrep fd`, then `rg -l . /mnt/Termios \| head` and `fd . /mnt/Termios \| head` | Both list files from the shared folder. |
| F9 | A folder from iCloud Drive mounted as in F5, then `git status` in a repository there, if one exists | Works; note the time it takes. |
| F10 | Settings > Filesystems: the switch **Include Linux Files in Device Backups** and the text under it. Optional, with iCloud Backup on: after a backup, the size listed for Termios under Settings > your name > iCloud > Manage Storage > Backups > this device | The switch is off and the text says the Linux file systems stay out of iCloud and computer backups. Note the listed size; a size near that of the Linux system (`du -sh /` gives an idea) with the switch off is a failure. |
| F11 | `sshfs` from the computer: `apk add sshfs`, `mkdir -p /mnt/laptop`, `sshfs -o reconnect,ServerAliveInterval=15,ServerAliveCountMax=3 USER@COMPUTER:DIRECTORY /mnt/laptop`; then `ls /mnt/laptop`, `grep fuse /proc/mounts`, `cp /etc/alpine-release /mnt/laptop/ && cmp /etc/alpine-release /mnt/laptop/alpine-release && echo same`, `rm /mnt/laptop/alpine-release`, `umount /mnt/laptop` | The listing of the computer's folder, a line for the mount, `same`, and the mount gone after `umount`. Note the time of the `ls`. A failure: an error about `/dev/fuse`, a hang, or the app ending. |
| F12 | With F11's mount in place: lock the phone for two minutes without the keep-alive, unlock, open Termios and run `ls /mnt/laptop` | The listing, at once or after at most about 45 seconds while `ssh` reconnects; files open across the pause may report I/O errors. Then `umount /mnt/laptop`. |

### Native rg

Builds from the `IPA build` workflow include ripgrep as a native program,
which runs `rg` at the device's full speed ([Native programs](NATIVE_PROGRAMS.md#native-rg)).
F8 installed the guest's own `rg`, which runs instead in the cases that page
lists. A tree for a search that takes a while and finds nothing:

```sh
d=0; while [ $d -lt 40 ]; do mkdir -p ~/rgq/d$d; f=0
  while [ $f -lt 50 ]; do printf 'line one\nline two\n' > ~/rgq/d$d/f$f.txt; f=$((f + 1)); done
  truncate -s 64M ~/rgq/d$d/a.bin; truncate -s 64M ~/rgq/d$d/b.bin; d=$((d + 1)); done
```

| Id | Do | Expected |
|---|---|---|
| F13 | `rg --version`; `NO_OFFLOAD=1 rg --version` | The first ends with a features line containing `-pcre2`, the native build; the second is the guest's build, with another features line. |
| F14 | `time rg -j1 -c --null-data zzqqxx-no-match ~/rgq` and let it finish; run it again and press Ctrl-C after a second; at once `time rg --version`, and again after 10 seconds | Note the first time. After Ctrl-C the prompt is back at once (`echo $?` gives 130); the next `rg --version` returns within 5 seconds (native or the guest's build), and the one 10 seconds later is the native build. A failure: a wait of more than 5 seconds, "another native program is running" (status 125), or the app ending. |
| F15 | `rg -n root /etc \| rg passwd`; then `for i in 1 2 3; do rg --sort path root /etc > /tmp/rg$i.txt & done; wait; cmp /tmp/rg1.txt /tmp/rg2.txt && cmp /tmp/rg1.txt /tmp/rg3.txt && echo same`; then `rg --version` | The pipeline prints the matching lines that contain `passwd`, such as those of `/etc/passwd`; the three at once give `same`; `rg --version` is still the native build. A failure: either command hangs, status 125, or different files. |
| F16 | `apk del ripgrep`, then F14's Ctrl-C step again, followed at once by `rg --version`; then `apk add ripgrep` | Without the guest's copy the next `rg` waits for the cancelled search to end, then prints the native build's version within 10 seconds. A failure: status 125 or a wait of a minute. |

## 6. Shortcuts

Linux runs shortcuts with `termios shortcut`, and shortcuts run Linux commands
with four actions Termios adds to the Shortcuts app
([Shortcuts](SHORTCUTS.md)). Run Command, Run Script File and Open Terminal
with Command are refused until **Allow Shortcuts to run commands** is turned
on (P6); Queue Job until **Allow Shortcuts to queue jobs** is.

| Id | Do | Expected |
|---|---|---|
| S1 | `termios shortcut "Termios Self-Test"` (the shortcut from 2.3) | Shortcuts comes to the front and returns; the command prints `ok`. |
| S2 | In Shortcuts, make a shortcut with the action **Run Command** (search "Termios"), Command `echo hi`, then **Show Result**. Run it with the permission Off. | The four actions, Queue Job included, are listed under Termios. The run fails with a message saying running commands is not allowed. |
| S3 | Turn the permission on (P6), run the shortcut again; then `grep shortcuts /run/termios/events.log` | `hi` is shown. Settings > Permissions > Activity lists both runs; `events.log` has one `shortcuts` line with `run-command exit 0 after N s`. |
| S4 | Close Termios from the app switcher, then run the shortcut | Termios starts in the background, Linux boots, `hi` comes back within 15 seconds. Note the time. |
| S5 | Change the command to `sleep 60` (Timeout left at 15), run it while Termios is in the background with a session open | The action fails at the timeout with a message suggesting Open Terminal with Command, within 20 seconds of the start. Open Termios: the app and its sessions are still there. Repeat after closing Termios from the app switcher. |
| S6 | Lock the device and run the `echo hi` shortcut through Siri | Refused with a message asking to unlock and run it again. Then turn on **Allow Shortcuts to run commands while the phone is locked** (P7) and repeat: `hi`. Turn both permissions Off afterwards. |
| S7 | `apk add htop`; a shortcut with **Open Terminal with Command** `htop`; close Termios from the app switcher and run the shortcut | Termios opens a new session running `htop`; quitting it (`q`) leaves a prompt in that session. In the same session, `sleep 10` and Ctrl-C: the session stays open. |
| S8 | With the GitHub command-line tool installed (`termios setup apply github-cli --yes`), Run Command `gh --version` | The version comes back in about a second, not after the 15-second timeout. |

Queue Job runs a template that Linux defines, under `termios jobd` (B10
started it). In Termios:

```sh
termios job template add echo-input -- cat
```

| Id | Do | Expected |
|---|---|---|
| S9 | A shortcut with **Queue Job** (Template `echo-input`, Input `from shortcuts`, Notify **Always**), then **Show Result**; run it with **Allow Shortcuts to queue jobs** off | The run fails with a message that Termios does not allow Shortcuts to queue jobs, naming the setting. |
| S10 | Settings > Permissions > **Allow Shortcuts to queue jobs**: turn it on; run the shortcut again; in Termios `termios job status ID` and `termios job logs ID` with the ID shown | Turning it on asks for a confirmation, then Face ID, Touch ID or the passcode. The shortcut shows a job ID at once; a notification reports the job's end; the job `succeeded` and its log is `from shortcuts`. Settings > Permissions > Activity lists the run under `shortcuts.jobs`. |
| S11 | Change the Template to `no-such-template` and run it | The shortcut still returns an ID; the job ends as `rejected` (`termios job status ID`), and the notification gives the reason. |
| S12 | `termios service stop jobd`; run the `echo-input` shortcut; `termios job list`; `termios service start jobd` | The result says the job waits for `termios jobd`; the job is listed as `submitted` and runs once the daemon starts. |
| S13 | With `termios service enable jobd` (B11), close Termios from the app switcher and run the shortcut; after a minute open Termios and run `termios job status ID` | The shortcut returns an ID within about 15 seconds; the job `succeeded`, or ran at the latest when Termios opened. Note which, and how long the shortcut took. Turn **Allow Shortcuts to queue jobs** off afterwards. |

## 7. Appearance

| Id | Do | Expected |
|---|---|---|
| A1 | Settings > Appearance > Theme: **Termios**, then **Termios Dark**, **Termios Light**, **phosphor-green** and **phosphor-amber**; switch the system between light and dark with **Termios** selected | Termios follows the system appearance (`#ebeef0` on `#12141a` in dark, `#12141a` on `#f0f0ec` in light); the others keep their own colours. A screenshot of each with `ls --color=always /` on screen. |
| A2 | Settings > Appearance > Accent: each of **Monochrome**, **Verdigris**, **Sodium**, **Cyanotype** and **Plum**; for each, select some text, latch ⌃ on the key bar and look at the tab strip with two sessions | The cursor block, the selection fill, the latched ⌃, the active tab and the checkmarks in Settings take the accent; program colours stay the same. Sodium on Termios Light is drawn darker. |
| A3 | `cat /proc/ish/defaults/accent`, then `printf '"plum"' > /proc/ish/defaults/accent`, then `printf '"pink"' > /proc/ish/defaults/accent` | `"monochrome"` (or the accent chosen); the second changes the accent at once; the third fails with an I/O error and changes nothing. |

## 8. Photos, text, dialogs, sound and MIDI

`apk add exiftool` installs the tool used below to read metadata. To list the
location and identifying fields of files:

```sh
meta() { for f in "$@"; do echo "== $f"; exiftool -a -G1 -s "$f" | grep -iE 'gps|location|city|country|sublocation|serial|owner|iso6709'; done; }
```

| Id | Do | Expected |
|---|---|---|
| M1 | `termios pick -n 5 ~/picks` (pick the HEIC photo with location and the others), then `meta ~/picks/*` | The originals, usually HEIC, with their GPS fields. |
| M2 | `termios pick --jpeg --max-edge 2048 --strip-location -n 5 ~/picks-conv`, then `ls -l ~/picks-conv` and `meta ~/picks-conv/*` | JPEG files, longer edge at most 2048, upright, and no GPS, place or serial fields. Any file listed under `"unconverted"` in the output names its reason. |
| M3 | `termios pick --strip-location -n 5 ~/picks-strip`, then `meta ~/picks-strip/*` and `cmp` against M1's files of the same name | HEIC and JPEG lose the location without re-encoding (same size within a few kilobytes). PNG keeps its GPS and arrives unchanged, and WebP and DNG arrive unchanged; these are listed under `"unconverted"`. |
| M4 | `termios pick -v ~/vids` with the 4K video, then `meta ~/vids/*` | The video exactly as stored, location included (pick never changes videos). |
| M5 | With the default Settings > Shared Photos (Convert off, Remove Location on): in Photos, share the HEIC, the Live Photo, the 4K video, the animated GIF and the WebP image to Termios (**Copy to Termios**), then `ls -l ~/Inbox` and `meta ~/Inbox/*` | Each import has a notice. HEIC and the video arrive without location; the GIF stays animated (`exiftool -FrameCount`); a file whose location could not be removed is named in the notice. Note what the Live Photo became (a still, a movie, both, or a folder), and how long the 4K video took before its notice. |
| M6 | Settings > Shared Photos: **Convert Shared Photos to JPEG** on; share the HEIC and the WebP again | JPEG files without location; the video, if shared again, is never converted. |
| M7 | Convert off, **Remove Location from Shared Photos** off; share the HEIC again; then turn Remove Location back on | The HEIC arrives with its location. |
| M8 | Drag a photo and the Live Photo from Photos onto the terminal (touch and hold the photo, move it a little, switch to Termios with another finger, drop) | The same as M5 for each file; note what the Live Photo became. |
| M9 | `termios convert-image ~/picks/IMG.HEIC ~/x.jpg` with one of M1's files; `termios ocr ~/x.jpg` | A JPEG; OCR prints the text it finds (nothing is fine for a photo without text). |
| M10 | The ProRAW DNG, if there is one: share it to Termios with the default settings | It arrives unchanged, named in the notice. |
| M11 | Text recognition: `termios pick -n 1 ~/ocr` with the screenshot; `termios ocr ~/ocr/*`; `termios ocr --json --lang en-US ~/ocr/* \| head -c 400`; `cat ~/ocr/* \| termios ocr --fast -`; `termios ocr --lang xx-XX ~/ocr/*; echo $?` | Plain text, one line per line of the screenshot; then one JSON object with `text`, `lines` (each with `confidence` and `box`), `width` and `height`; then the text again; then status 2 with the list of languages offered. Note the seconds of the first run. |
| M12 | `termios dialog checkbox "Run which checks?" lint unit e2e` (switch on `unit` and `e2e`); `termios dialog date -d 2027-01-15 "Start date"`; `termios dialog time -d 09:30 "Alarm"`; `termios dialog counter -r 1,20 -d 2 "Copies"` (hold **+** for a moment) | Each is a sheet titled "A Linux program asks" that cannot be swiped away, and whose OK takes taps only a moment after it appears. They print `unit` and `e2e` on two lines, `2027-01-15`, `09:30`, and the number shown; holding **+** repeats. Cancel exits 1. |
| M13 | Optional: Settings > General > Language & Region > Calendar to Japanese or Buddhist, then the `date` dialog of M12 again; set the calendar back | Still `2027-01-15`: dates are printed in the Gregorian calendar. |

A sound file for `termios media`, a 440 Hz tone of two minutes:

```sh
python3 -c 'import math, struct, wave; w = wave.open("/root/tone.wav", "wb"); w.setnchannels(1); w.setsampwidth(2); w.setframerate(22050); w.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 440 * i / 22050))) for i in range(22050)) * 120); w.close()'
```

| Id | Do | Expected |
|---|---|---|
| M14 | With the silent switch on: `termios media play ~/tone.wav`; `termios media pause; termios media info`; `termios media resume`; switch to another app and back, then `termios media info`; `termios media resume`; `termios media stop`; `termios media pause; echo $?` | The tone plays despite the silent switch, and `play` returns at once with `state` `playing`. After `pause`, `paused` with `paused_by` `command`; after leaving the app, `paused_by` `background`; `resume` continues it. After `stop` nothing plays, and the last `pause` exits 1. |

MIDI, first with nothing connected, then with the instrument:

| Id | Do | Expected |
|---|---|---|
| M15 | Without an instrument: `termios midi list; echo $?` | No prompt, nothing on standard output, a note on standard error, status 0. |
| M16 | Connect the instrument; `termios midi list` | A prompt for **MIDI instruments** (tap **Allow Once**); one line per source and destination: index, name, maker. Note them. |
| M17 | `termios midi monitor`, play a few keys and move a control, then Ctrl-C | A prompt, then one line per message: the source's index, a tab, the bytes and a description such as `note-on channel=1 note=60 velocity=100`; Ctrl-C ends it with status 130. |
| M18 | `termios midi send 0 --note 60 --velocity 80 --ms 500` with the destination's index; `termios midi send 0 90 3c 64 80 3c 00`; `termios midi send 0 90 3c; echo $?` | The instrument plays (or shows) middle C for half a second, then a very short one; the last exits 2 without sending anything. |
| M19 | Settings > Permissions > **MIDI instruments** to **Session** (it asks for authentication); `termios midi monitor; echo $?` and tap **Allow All Programs for Now**; switch to another app and back | The monitor ends by itself with status 5 when Termios goes to the background. Set the level back to **Ask**. |

Bluetooth LE, first with the permission as installed, then with no device
nearby, then with the device:

| Id | Do | Expected |
|---|---|---|
| M20 | `termios ble scan; echo $?` | No prompt and no iOS dialog; "denied by policy", status 5. |
| M21 | Settings > Permissions > **Bluetooth devices** to **Session** (it asks for authentication); with the Bluetooth device switched off or away: `termios ble scan -d 3; echo $?`, tap **Allow All Programs for Now** | iOS asks once for Bluetooth access (allow it); then the nearby devices other phones and gadgets advertise, or none and a note on standard error; status 0. Note how many were listed. |
| M22 | Still without the device: `termios ble info name:NoSuchDevice; echo $?`; turn Bluetooth off in Control Center, `termios ble scan; echo $?`, turn it back on | Status 9 after about 4 seconds ("no device named ..."); then status 8 with "Bluetooth is off", and no iOS dialog. |
| M23 | Switch the device on; `termios ble scan -d 5`; `termios ble info DEVICE` with its identifier or `name:` and its name | The device among the lines; then its services and characteristics with their properties. A device that pairs shows iOS's pairing prompt within 10 seconds. |
| M24 | A characteristic `info` showed as `read`: `termios ble read DEVICE UUID`; one showed as `notify`: `termios ble notify DEVICE UUID --count 5; echo $?`, then `termios ble notify DEVICE UUID` and switch to another app and back | A line of hex; five lines of hex and status 0; the last ends with status 3 when Termios goes to the background, and `termios ble scan` finds the device advertising again. |
| M25 | A UART board: `printf 'hello\n' \| termios ble uart DEVICE; echo $?`; then a command the board answers late (after 2 seconds or more): `printf 'CMD\n' \| termios ble uart -d 10 DEVICE; echo $?`; while `termios ble uart DEVICE` runs, switch the board off | The board receives `hello`, what it answers is printed, and the command ends about 1 second after the last byte; status 0. With `-d 10` the late answer is printed and the command ends after 10 seconds; status 0. Switching the board off ends the third with status 9. Set **Bluetooth devices** back to **Off**. |

The commands for Termux:API's camera, microphone, sensor, notification, toast,
text message and contact commands, with the permissions as installed first:

| Id | Do | Expected |
|---|---|---|
| M26 | `termios camera --list \| head -c 600`; `termux-camera-info \| head -c 600` | No prompt and no iOS dialog; the back wide-angle camera first and the front one second, with `photo_sizes`, `exposure_modes`, `flash` and the rest; then Termux's fields with ids `0`, `1` and so on. Note the cameras listed. |
| M27 | `termios camera --capture ~/c.jpg; echo $?`; `termios contacts --all; echo $?` | No prompt and no iOS dialog for either; "denied by policy" naming `camera.capture`, then `contacts.list`; status 5 twice. |
| M28 | Settings > Permissions > **Photos without the camera screen** to **Session** (it asks for authentication; read its footnote); `termux-camera-photo -c 1 ~/selfie.jpg; echo $?`, tap **Allow All Programs for Now**; then `termux-camera-photo ~/back.jpg`, and `meta ~/selfie.jpg ~/back.jpg` | Termios's prompt first, then iOS's camera access request (allow it); a banner at the top names the program while the camera is on, a short haptic tap (and the shutter sound unless silenced), status 0. The second takes the back camera without a prompt. Both files are JPEG without GPS fields. |
| M29 | `termios camera --capture ~/x.jpg` and tap **Stop** in the banner at once; then `termios camera --capture ~/y.jpg` and switch to another app at once | Status 1 and no `x.jpg`; then status 3 and no `y.jpg`. Set the level back to **Off**. |
| M30 | Settings > Permissions > **Read all contacts**: read the footnote, set **Session**; `termux-contact-list \| head -c 400`, tap **Allow All Programs for Now** | The footnote says that at Always every Linux program can read all contacts without asking. Termios's prompt, then iOS's contacts request (allow it); then `[{"name":...,"number":...},...]` sorted by name. Set the level back to **Off**. |
| M31 | `termux-microphone-record -f ~/memo.m4a -l 20`, tap **Allow Once**; `termux-microphone-record -i`; speak a few words; `termux-microphone-record -q`; then `termux-microphone-record -d` and switch to another app at once; come back, `termux-microphone-record -i` | "Recording started: /root/memo.m4a" and "Max Duration: 00:20"; a banner naming the program with Stop, and iOS's orange dot; `-i` prints `isRecording` true with the file; `-q` prints "Recording finished" and the orange dot goes out at once. The second recording ends when Termios leaves the front; `-i` then prints `{"isRecording":false}` and its file exists. `termios media play ~/memo.m4a` plays the words. |
| M32 | `termux-sensor -s 'rotation,step,linear' -n 3 -d 500` while turning the phone; `termux-sensor -l` | Three lines with `Rotation Vector` (four values), `Step Counter` (today's steps, as the Health app shows them) and `Linear Acceleration`; iOS asks once for Motion & Fitness. Lying flat, screen up, `termux-sensor -s acc -n 1` shows about +9.8 as the third value. |
| M33 | `termux-notification -t Termios -c "Tap me" -i tap1 --action 'date > ~/tapped' --button1 Hi --button1-action 'echo hi > ~/hi'`; lock the phone; tap the notification and unlock; then `cat ~/tapped`; post it again and press **Hi** instead; `cat ~/hi`; post it a third time and run `termux-notification-remove tap1` | The tap opens Termios and `~/tapped` holds the time; **Hi** writes `~/hi` without opening Termios. After the removal nothing runs when the notification would have been tapped (it is gone). |
| M34 | `termux-notification -c "With a picture" --image-path ~/selfie.jpg`; `termux-toast -g top -b teal -c white "A toast"`; `termux-toast -s "Later"` and switch away within a second | The notification shows the photo (touch and hold to see it large). The toast is a banner at the top marked "From a Linux program" for about 3.5 seconds; the second, with Termios not in front, is printed on the terminal instead. |
| M35 | `termux-sms-send -n 5550100 "hello"; echo $?`; Settings > Permissions > **Other Apps' Link Types**: add `sms` as **Ask**; the same again, tap **Allow Once**, then **Cancel** in Messages; once more, and send it to a number of your own | Status 5 and nothing shown; then the Messages sheet with the number and "hello", status 1 and "cancelled"; then status 0 and "sent". Remove `sms` from the list. |

## 9. Clipboard and diff

| Id | Do | Expected |
|---|---|---|
| C1 | `echo hello > /dev/clipboard`, then `cat /dev/clipboard` | `hello`; the read asks for **Read the clipboard** unless allowed since Termios last came to the front (see P11 and P16). |
| C2 | In Photos, copy the portrait photo; then `termios clipboard types` and `termios clipboard get -t image/png -o p.png`, then `termios quicklook p.png` | `image/png`; a PNG of at most 4096 pixels on its longer edge, upright. |
| C3 | `wl-paste --list-types`, then `wl-paste --type image/png > w.png` and `xclip -selection clipboard -t image/png -o > x.png`; `cmp w.png x.png && echo same` | `image/png` listed; both files are PNG images. |
| C4 | `termios clipboard set -t image/png ~/picks-conv/IMG.jpg` with one of M2's files, then paste in Notes or Messages | The image pastes, upright. |
| C5 | A small diff: the commands below, the first block. Look at it in portrait, then turn the device sideways. | A sheet with the file list, red and green lines with changed words marked, and, sideways, a **Side by side** switch. Closing the sheet ends the command with status 0. |
| C6 | A diff over 4 MiB: the second block. | The view opens without freezing the app, says the input was cut, and asks for **Show this file** for the large file. Note the seconds until the sheet appears, and whether Termios stays responsive. |

```sh
apk add git
mkdir -p ~/difftest && cd ~/difftest && git init -q
printf 'one\ntwo\nthree\nfour\nfive\n' > small.txt
seq 1 60000 | sed 's/$/ line of text for the diff check/' > big.txt
git add . && git -c user.name=test -c user.email=test@example.com commit -qm start
sed -i 's/two/TWO/; s/four/4/' small.txt
termios diff -- small.txt
```

```sh
cd ~/difftest && sed -i 's/line of/LINE OF/' big.txt
git diff | wc -c      # more than 4194304 bytes
termios diff
git checkout -q .
```

## 10. Terminal

| Id | Do | Expected |
|---|---|---|
| T1 | `sleep 100`, then tap ⌃ and type `c` | The sleep stops. |
| T2 | Touch and hold the scrolling key strip | The Key Bar editor opens. Add a key with label `ls` and `text:ls\n`; it runs `ls` when tapped. |
| T3 | Tap ✎, type `echo compose works`, tap **Send** | The command runs. |
| T4 | Tap ⧉ (or the **+** in the tab strip) | A second session; tabs appear. |
| T5 | `echo https://example.com`, touch and hold the link, choose **Open Link** | The browser opens the page after a confirmation. |
| T6 | With a hardware keyboard: ⌘T, ⌘F, ⌘E | New session, find bar, compose box. |
| T7 | Close Termios from the app switcher and open it again; then turn on Settings > Terminal > Restore Screens (off by default) and repeat | First a hint, "Screens from the last run were not kept", with a **Settings** button; after turning the setting on, the previous screens return with a line starting "Previous session ended". If the hint does not appear the first time, note whether the keep-alive was on: with it on, iOS may count the close as a clean end. |
| T8 | With two sessions, type `exit` in one while turning the device between portrait and landscape; repeat ten times | The session closes each time and the interface never freezes. |

### Logging in from another computer

The SSH server is Alpine's OpenSSH, set up by `termios sshd`
([Log in from another computer](INBOUND_ACCESS.md)). It needs **Allow
servers on the local network** on (P22) for anything but `loopback`. On the
computer, copy the public key (`cat ~/.ssh/id_ed25519.pub`) and send it to
the phone's clipboard, for example through a note.

| Id | Do | Expected |
|---|---|---|
| T9 | Turn **Allow servers on the local network** on; `termios sshd setup --listen wifi` (answer yes), `termios sshd add-key --clipboard`, `termios sshd start`, `termios keepalive on`; on the computer `ssh -p 8022 root@ADDRESS` with the printed address | `setup` installs `openssh-server` and creates a host key; `add-key` shows the key's fingerprint and asks; `start` prints the address and the host key fingerprint, which the computer's first connection shows too. The login gives a `#` prompt where `uname -m` prints `aarch64`. Note the seconds the login takes. |
| T10 | On the computer: `ssh -p 8022 -o PubkeyAuthentication=no root@ADDRESS` | Refused at once with `Permission denied (publickey)`: no password is asked. |
| T11 | On the phone `termios keep shared -- sh`; on the computer `ssh -t -p 8022 root@ADDRESS termios keep shared`, then type `echo from-the-computer` there | Both show the same shell, and the line typed on the computer and its output appear on the phone too. Detach on both with ⌃B then `d`; `termios keep stop shared` and `termios keep forget shared`. |
| T12 | Lock the phone for a minute with the keep-alive on, while the computer's session runs `while sleep 5; do date; done`; unlock | The dates continue without a gap of more than a few seconds. Note any gap. |
| T13 | Turn **Allow servers on the local network** off; on the computer, log in again; then on the phone `termios sshd restart; echo $?` and `termios sshd status` | The running server still accepts the login until it is restarted, as the setting's footnote says; `restart` stops it and refuses to start it, naming the setting; `status` says the server is reachable from this phone only. Then `termios sshd stop` and `termios keepalive off`. |

## 11. Kernel and memory

These checks run the same test programs as the kernel tests in CI, now on the
device's 16 KiB host pages and under iOS's memory limit. They need a compiler
in the guest (a few hundred MiB), and the test sources from the commit the build
came from (replace `master` with that commit):

```sh
apk add build-base linux-headers bash python3
REV=master
mkdir -p ~/devcheck && cd ~/devcheck
for t in short-read exec-truncate opath symlink-types tmpfs-ops tmpfs-limits umount-tmpfs pty-kill; do
  wget -q -O $t.c "https://raw.githubusercontent.com/xalrk/termios/$REV/tests/arm64/fs/$t.c" || echo "no source: $t"
done
for t in short-read exec-truncate opath symlink-types tmpfs-ops tmpfs-limits umount-tmpfs pty-kill; do
  gcc -O2 -static -o $t $t.c -pthread -lutil || echo "build failed: $t"
done
ls -l
```

Run them one at a time and keep the output; the app must survive each one.
Each line below appends to `~/devcheck/results.txt`:

```sh
cd ~/devcheck
run() { echo "== $*" >> results.txt; "$@" >> results.txt 2>&1; echo "exit $?" >> results.txt; tail -n 3 results.txt; }
run ./short-read
run ./exec-truncate /tmp
run ./opath /tmp
run ./opath /mnt/Termios
run ./symlink-types /tmp
run ./symlink-types /mnt/Termios
run ./tmpfs-ops /tmp
run ./tmpfs-limits /tmp
run ./umount-tmpfs /tmp
for m in fg bg master-first concurrent shell; do run ./pty-kill $m; done
```

| Id | Check | Expected |
|---|---|---|
| K1 | `short-read`: short reads, 1 GiB reads, a read, a write and futex calls on a page wholly past the end of a mapped file | `short-read-ok`, with `futex wait past EOF: EFAULT` and `read into a page past EOF: EFAULT` among the lines. The app stays up. |
| K2 | `exec-truncate /tmp`: a running program whose file is truncated in place, as `cp new prog` does | `truncating the running program: Text file busy`, as on Linux, then `exec-truncate-ok`; the app stays up. |
| K3 | `opath` and `symlink-types` in `/tmp` and in the shared folder | No crash. The output is compared with the same programs run natively in CI; send it back as it is. On a mounted folder, O_PATH opens of special files may differ from Linux (iOS has no O_PATH); that is what this run shows. |
| K4 | `tmpfs-ops`, `tmpfs-limits`, `umount-tmpfs` | `tmpfs-limits-ok`, `umount-tmpfs-ok` and no failed line in `tmpfs-ops`. |
| K5 | `pty-kill` in five modes: a shell on a pseudo-terminal killed while its terminal is open | `pty-kill-ok` for each, and the app stays up. |

The remaining checks are written out here:

**K6. 16 KiB host pages under 4 KiB guest pages.** The device maps memory in
16 KiB pages and the guest in 4 KiB pages, so four guest pages share one host
page. Changing the protection of one must leave its written neighbours as
they were. CI runs on 4 KiB pages and cannot see this. If the program prints
nothing for 30 seconds, press Ctrl-C and note "hangs" with the last line.

```sh
cd ~/devcheck && cat > pages.c <<'EOF'
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
static sigjmp_buf env;
static int bad;
static void on_fault(int s) { siglongjmp(env, s); }
static int can_write(char *p) { if (sigsetjmp(env, 1)) return 0; *(volatile char *)p = 7; return 1; }
static int can_read(char *p) { if (sigsetjmp(env, 1)) return 0; (void)*(volatile char *)p; return 1; }
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fflush(stdout); bad |= !ok; }
int main(void) {
    signal(SIGSEGV, on_fault);
    signal(SIGBUS, on_fault);
    char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 16; i++) p[i * 4096] = (char) i;
    mprotect(p + 4096, 4096, PROT_READ);
    mprotect(p + 8192, 4096, PROT_NONE);
    check(can_write(p), "page 0 writable next to a read-only page");
    check(can_write(p + 12288), "page 3 writable next to a no-access page");
    check(!can_write(p + 4096), "writing the read-only page faults");
    check(can_read(p + 4096) && p[4096] == 1, "the read-only page kept its data");
    check(!can_read(p + 8192), "reading the no-access page faults");
    mprotect(p + 8192, 4096, PROT_READ);
    check(can_read(p + 8192) && p[8192] == 2, "the page made readable again kept its data");
    check(!can_write(p + 8192), "and is still not writable");
    mprotect(p + 4096, 8192, PROT_READ | PROT_WRITE);
    check(can_write(p + 4096) && can_write(p + 8192), "both writable again");
    int kept = 1;
    for (int i = 4; i < 16; i++) kept &= p[i * 4096] == (char) i;
    check(kept, "pages 4 to 15 untouched");
    char *q = mmap(NULL, 1UL << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    q[0] = 1;
    mprotect(q + 4096, 4096, PROT_NONE);
    mprotect(q + 4096, 4096, PROT_READ);
    check(can_write(q) && can_write(q + 8192), "1 GiB reservation: neighbours of a page made NONE then READ stay writable");
    puts(bad ? "pages-failed" : "pages-ok");
    return bad;
}
EOF
gcc -O1 -o pages pages.c && run ./pages
```

Expected: every line `ok` and `pages-ok`.

**K7. Links and renames at the edge of a mounted folder.**

```sh
cd /mnt/Termios && mkdir -p edge && cd edge
echo inside > f; ln -s f rel; ln -s /etc/alpine-release abs; ln -s ../../.. up
cat rel; cat abs; ls up/ | head -n 5
echo x > /mnt/Termios/edge/move.txt
ln /mnt/Termios/edge/move.txt /root/move-link; echo "ln: $?"
python3 -c 'import os; os.rename("/mnt/Termios/edge/move.txt", "/root/move.txt")'
mv /mnt/Termios/edge/move.txt /root/ && ls -l /root/move.txt
mv /mnt/Termios /mnt/Termios-renamed; echo "mv mount point: $?"
cd ~ && rm -rf /mnt/Termios/edge /root/move.txt
```

Expected: `inside`, then `3.24.2` (the guest's own file: links are resolved
by the guest), then the guest's root directory listing (`..` never leads into
the app's or the device's files); `ln` fails with "Invalid cross-device link";
Python raises `OSError: [Errno 18] Invalid cross-device link`; `mv` copies the
file instead; renaming the mount point fails with "Resource busy". In the
Files app, `rel`, `abs` and `up` are small regular files.

**K8. Programs that outlive their shell, and a killed shell.**

```sh
sh -c 'sleep 600 & echo started'
ps -o pid,ppid,stat,args | grep '[s]leep 600'
```

Expected: `started`, then a `sleep 600` line whose parent is 1. Close this
session with `exit`, open a new one, and run the `ps` line again: the `sleep`
is still there. Then, in a second session, run `echo $$` and `sleep 300 &`;
from the first session run `kill -9 PID` with that number. Expected: the
second session closes, the app stays up, and `ps -o pid,ppid,stat,args` shows
no zombie (`Z`) left behind. Note what became of the `sleep 300`.

**K9. A file mapped past its end, on the guest filesystem and on the shared
folder.** A read, a futex wait and a store into a page wholly past the end of
a mapped one-byte file. These used to end the app; K1 covers `/tmp` only.

```sh
cd ~/devcheck && cat > pasteof.c <<'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static sigjmp_buf env;
static void on_fault(int s) { siglongjmp(env, s); }
int main(int argc, char **argv) {
    char path[4096];
    snprintf(path, sizeof path, "%s/pasteof-test", argc > 1 ? argv[1] : "/tmp");
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, "x", 1) != 1) { perror(path); return 2; }
    char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 2; }
    int zero = open("/dev/zero", O_RDONLY);
    errno = 0;
    ssize_t n = read(zero, p + 32768, 1);
    printf("read into a page past the end: %zd, %s (expected -1, Bad address)\n", n, strerror(errno));
    struct timespec soon = {0, 1000000};
    errno = 0;
    long r = syscall(SYS_futex, p + 32768, FUTEX_WAIT, 0, &soon, NULL, 0);
    printf("futex wait past the end: %ld, %s (expected -1, Bad address)\n", r, strerror(errno));
    signal(SIGBUS, on_fault);
    signal(SIGSEGV, on_fault);
    int sig = sigsetjmp(env, 1);
    if (sig == 0) { *(volatile char *) (p + 32768) = 1; puts("store past the end: no signal"); }
    else printf("store past the end: %s (expected Bus error)\n", strsignal(sig));
    unlink(path);
    puts("pasteof-done");
    return 0;
}
EOF
gcc -O1 -o pasteof pasteof.c && run ./pasteof /root && run ./pasteof /mnt/Termios
```

Expected, for each folder: the read and the futex wait fail with "Bad address",
the store ends in a bus error that the program catches, then `pasteof-done`;
the app stays up.

**K10. tmpfs and shared memory.**

```sh
mkdir -p /mnt/t && mount -t tmpfs t /mnt/t
python3 -c 'import mmap, os; f = os.open("/mnt/t/a", os.O_RDWR | os.O_CREAT); os.write(f, b"x" * 4096); m = mmap.mmap(f, 4096); m[0:1] = b"y"; print("tmpfs mmap ok")'
grep -E 'MemTotal|MemFree|Shmem:' /proc/meminfo
umount /mnt/t
```

Expected: `tmpfs mmap ok` (the backing file lives in the app's temporary
directory, which iOS lets the app write) and the three lines of
`/proc/meminfo`.

**K12. An open file passed over a Unix socket** (`SCM_RIGHTS`, as Wayland
compositors and many servers do):

```sh
python3 -c 'import os, socket; a, b = socket.socketpair(socket.AF_UNIX); r, w = os.pipe(); socket.send_fds(a, [b"x"], [w]); m, fds, _, _ = socket.recv_fds(b, 1, 1); os.write(fds[0], b"ok"); print(os.read(r, 2))'
```

Expected: `b'ok'`, and the app stays up.

**K11. Memory near the limit.** Run these last, with nothing else open in
Termios: they find where iOS stops the app, and the app may end. Each writes
its progress to a file in the home directory first, so the record survives.

First a tmpfs fill. All tmpfs mounts share one budget, half of the smaller of
the device's memory and the guest's 4 GiB cap, so the fill should stop with
"No space left on device" at about 2 GiB, unless iOS ends the app first:

```sh
mkdir -p /mnt/t && mount -t tmpfs t /mnt/t && i=0
while dd if=/dev/zero of=/mnt/t/f$i bs=1M count=128 2>/dev/null; do
  i=$((i + 1))
  echo "$((i * 128)) MiB $(grep Shmem: /proc/meminfo) $(tr -d '\n' < /run/termios/memory.json)" >> ~/tmpfs-fill.log
  sync
done
echo "stopped after $((i * 128)) MiB" >> ~/tmpfs-fill.log; tail -n 3 ~/tmpfs-fill.log
umount /mnt/t
```

Then one process allocating and touching memory in 64 MiB steps, which asks
Termios to signal it on a memory warning:

```sh
cd ~/devcheck && cat > memhog.c <<'EOF'
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static volatile sig_atomic_t warnings;
static void on_warning(int s) { (void) s; warnings++; }
int main(void) {
    int log = open("/root/memhog.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    signal(SIGUSR1, on_warning);
    sleep(3);
    for (size_t mib = 64;; mib += 64) {
        char *p = malloc(64 << 20);
        if (!p) { dprintf(log, "malloc failed at %zu MiB\n", mib); return 1; }
        memset(p, 1, 64 << 20);
        char budget[400] = "";
        int fd = open("/run/termios/memory.json", O_RDONLY);
        if (fd >= 0) { ssize_t n = read(fd, budget, sizeof budget - 1); if (n > 0) budget[n] = 0; close(fd); }
        for (char *c = budget; *c; c++) if (*c == '\n') *c = ' ';
        dprintf(log, "%zu MiB warnings=%d %s\n", mib, (int) warnings, budget);
        fsync(log);
        sleep(1);
    }
}
EOF
gcc -O1 -o memhog memhog.c
./memhog & termios keepalive memory watch $! USR1; wait $!; echo "memhog ended: $?"
```

Afterwards, or after reopening Termios if it ended, run:

```sh
tail -n 3 ~/tmpfs-fill.log ~/memhog.log
termios keepalive last-exit
cat /run/termios/memory.log
```

Note the last line of each log, whether `warnings` rose above 0 and at what
size, how `memhog` ended (killed by the guest's limit, `malloc failed`, or the
app ended by iOS), and the last-exit reason. Compare the figures with the
self-test's `memory.ceiling-*`.

## 12. Network policy with a loopback VPN

Only with a loopback VPN app installed (see [part 1](#the-loopback-vpn-and-the-pairing-file)).
Turn the VPN on, then:

```sh
termios network | grep -o '10\.7\.0\.[0-9]*'
nc -w 3 10.7.0.1 62078 < /dev/null; echo "status $?"
nc -w 3 127.0.0.1 62078 < /dev/null; echo "status $?"
python3 -c 'import socket; s = socket.socket(socket.AF_INET6); s.settimeout(3); s.connect(("fe80::1%lo0", 62078))'
dmesg | grep NETPOLICY | tail -n 5
wget -q -O /dev/null https://example.com && echo "internet ok"
```

| Id | Expected |
|---|---|
| N1 | An address in 10.7.0.0/24 while the VPN is on. |
| N2 | Both `nc` lines fail with "Connection refused" (status 1). |
| N3 | Python fails: `ConnectionRefusedError`, or an address error if the scope `lo0` is unknown to the guest; it never connects. |
| N4 | `NETPOLICY refused ... port=62078` lines in `dmesg`. |
| N5 | `internet ok`: other traffic is not affected. |

Turn the VPN off and repeat `nc -w 3 10.7.0.1 62078`: refused or unreachable,
since nothing listens there then.

## 13. Speed and memory

CI measures the guest on GitHub's `ubuntu-24.04-arm` runners (Neoverse-N2, 4
CPUs) with the Linux command-line build. [Tool compatibility](TOOL_COMPATIBILITY.md)
has the figures for run 46745916504 on 1 December 2026. Repeat a few on the
device; network speed is part of each install time:

| Id | Do | CI, guest | CI, native |
|---|---|---|---|
| R1 | `time termios setup base --yes` | 16.3 s, peak 89 MiB | 1.7 s |
| R2 | `time termios setup test base` | 2.0 s | 0.2 s |
| R3 | `time termios setup apply python --yes` | 123 s, peak 159 MiB | 3.9 s |
| R4 | `time termios setup test python` | 7.0 s | 0.2 s |
| R5 | The `bench.*` lines of the full self-test (2.2) | no CI figure yet | |

The [JIT lane](JIT_LANE.md) runs `tsc` and `esbuild` in a hidden web view,
whose JavaScript has a JIT, instead of under the interpreter. Off by
default:

| Id | Do | Expected |
|---|---|---|
| R6 | The **Preparation** block of [First device session](JIT_LANE.md#first-device-session) (about 40 MB); then `cd ~/midsize && TERMIOS_JIT_FALLBACK=0 termios jit tsc --noEmit -p .; echo $?` | `termios jit-exec: denied by policy (jit: turned off)` and status 69, while **Run tools in the JIT lane** is off. |
| R7 | The five numbered steps of [First device session](JIT_LANE.md#first-device-session), with **Run tools in the JIT lane** at **Always** | The results and times that page asks for. A failure: status 69 with the setting on (the page did not start), or Termios ending. Set the level back to **Off**. |

For memory, run `termios keepalive memory` at an idle prompt and again after
R3, and note the footprint and what is left. Note the device's temperature
(cool, warm, hot) after R3 and whether `termios info` reports a thermal state
other than nominal.

## 14. Guest tools installed by hand

[Snapshots](SNAPSHOTS.md) and the [session journal](SESSION_JOURNAL.md) are
guest tools that are not installed with the app. If there is time, install
them from the same commit. The [job spool](JOB_SPOOL.md) tools (`termios
job`, `termios jobd` and `termios service`) and `termios keep` are installed
with the app; B7 to B11 check them.

```sh
apk add git python3
git clone -q --depth 1 https://github.com/xalrk/termios ~/termios-src
cd ~/termios-src
install -m 755 tools/snapshot/termios-snapshot /usr/local/bin/termios-snapshot
install -m 755 tools/session-journal/termios-journal /usr/local/bin/termios-journal
install -d /usr/local/share/termios && install -m 644 tools/session-journal/journal.sh /usr/local/share/termios/journal.sh
```

| Id | Do | Expected |
|---|---|---|
| G1 | `termios snapshot create before ~/difftest`, change a file there, `termios snapshot diff before`, then `termios snapshot restore before --dry-run` | The changed file is listed by `diff` and by the dry run. Note the time of `create`. |
| G2 | Add `. /usr/local/share/termios/journal.sh` to `~/.shrc` (and `ENV=$HOME/.shrc` to `~/.profile`), open a new session, run `sleep 300`, close Termios from the app switcher, open it | The new shell reports the session that ended without exiting, with `running: sleep 300` and a `termios journal resume` line. |

## Known, do not report

These are known on commit 0219b4a3 and described in the feature guides:

- A native `rg` stopped with Ctrl-C still searches to the end a file it had
  already mapped (it maps the files named on its command line when there are
  at most ten); until it ends, the next `rg` runs the guest's copy or waits
  ([Native programs](NATIVE_PROGRAMS.md#interrupting-a-program)).
- While **Allow servers on the local network** is off, a server bound to
  `::` answers on 127.0.0.1 but not on `[::1]`, a UDP server on a fixed port
  cannot send to other hosts, and joining a multicast group fails. A server
  already listening on the network when the setting goes off keeps listening
  until it is restarted (T13). Native programs open their own sockets, which
  the setting does not cover
  ([Servers on the network](GUEST_POLICY.md#servers-on-the-network)).
- Taking `navigator.geolocation` away from pages is best effort: a frame
  WebKit runs no script in can still reach it, and WebKit then asks with its
  own prompt.
- FUSE mounts such as `sshfs` are not restored after iOS ends the app.
- A kept program restarted after the app was stopped loses its memory, its
  screen and its child processes; only what it saved to disk comes back.
- Not possible on iOS: starting when the phone starts, running after the app
  is closed from the app switcher, guaranteed background time, push or
  time-sensitive notifications, USB and serial devices other than MIDI
  instruments, raw sockets and VPN interfaces, GPU access for guest programs,
  other apps' data.
- Restore Screens brings back screens, not programs or their working
  directories.

## What to send back

1. The self-test reports: `~/termios-selftest-*.txt` and `.json`.
2. `~/devcheck/results.txt`, `~/tmpfs-fill.log` and `~/memhog.log`.
3. These, as one file: run the block below and send `~/device-day.txt`.
4. Screenshots: the icon in three modes (L1), Settings with the wordmark
   (L4), the consent prompt (P2) and its **Deny for Now** note (P17), each
   theme (A1), the **DEV** marker (P27), the dialog sheets (M12), the diff
   sheet in portrait and landscape (C5, C6), and every error.
5. The table below, filled in.

```sh
{ termios version; termios facts; termios permissions; termios keepalive status
  termios keepalive last-exit; termios keepalive memory; termios mounts
  for f in last-exit.json gaps.log memory.log; do echo "== $f"; cat /run/termios/$f; done
  echo "== events.log"; tail -n 100 /run/termios/events.log
  echo "== dmesg"; dmesg | tail -n 100; } > ~/device-day.txt 2>&1
cp ~/device-day.txt ~/termios-selftest-* /mnt/Termios/
```

The file holds the device model, iOS version, the signing team identifier,
mount names and recent events; read it before sending.

| Id | Result | Note |
|---|---|---|
| I1 to I3 install | | Tool and version, Apple ID type: |
| L1 to L5 first launch | | First boot seconds; Last Fault line, if any: |
| 2.1 quick self-test | | Passed, failed, warnings, skipped: |
| 2.2 full self-test | | Passed, failed, warnings, skipped; `memory.ceiling-*`: |
| 2.3 guided self-test | | |
| D1 to D2 | | |
| P1 to P18 | | |
| P19 to P25 servers, web, mounts | | |
| P26 to P29 developer mode | | |
| B1 to B5 | | |
| B6 one hour locked | | Ticks, gaps, battery before and after: |
| B7 to B11 kept programs, job spool | | |
| F1 to F12 | | Termios's backup size (F10): |
| F13 to F16 native rg | | Seconds of the full search (F14): |
| S1 to S8 | | |
| S9 to S13 Queue Job | | Seconds for S13: |
| A1 to A3 | | |
| M1 to M13 | | What the Live Photo became: |
| M14 to M19 sound and MIDI | | Instrument used: |
| M20 to M25 Bluetooth | | Device used; devices M21 listed: |
| M26 to M35 Termux camera, microphone, sensors, notifications, SMS, contacts | | Cameras M26 listed: |
| C1 to C6 | | Seconds until the 4 MiB diff showed: |
| T1 to T8 | | |
| T9 to T13 SSH | | Seconds to log in: |
| K1 to K12 | | Where memory stopped: |
| N1 to N5 | | |
| R1 to R7 | | JIT lane figures: |
| G1 to G2 | | |

Device model and iOS version:

Installer and its version, and Apple ID type (free or paid):

Commit of the build:
