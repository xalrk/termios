# Permissions and safe mode

Part of the [Termios manual](README.md). [Guest permission policy](../GUEST_POLICY.md)
is the reference. The policy core and broker are tested on Linux and macOS in
CI.

## Why there is a policy

Linux programs can reach the phone through the `termios` commands and the
`/dev/clipboard` and `/dev/location` devices. Some programs read untrusted
text, such as web pages, issues, or a package's install script, and could be
steered into using those commands. The permission policy is Termios's way of
deciding, outside the guest, which of those requests go ahead. A Linux
program, even one running as `root`, cannot read or change the decision.

## What is in place on this version

| Part | State |
|---|---|
| Settings > Permissions: a level for each capability, allow-lists, safe mode, the activity list | In place. |
| `termios permissions`: print the policy as JSON, open the settings, send a test request | In place. |
| Storage of the policy in the iOS Keychain, outside the guest | In place. |
| Linux programs cannot mount host folders themselves: `mount -t real`, `mount -t ios`, and `mount -t ios-unsafe` are refused; folders reach Linux only through the Files picker | In place. |
| Linux programs can change only appearance settings and the key bar through `/proc/ish/defaults` | In place. |
| Each `termios` command, `/dev/clipboard`, and `/dev/location` asking the policy before they act, the consent prompt for real requests, and exit status 5 on a denial | In place. A command without a rule in the policy is refused. |

These protections apply in addition to the levels, whatever the settings
say:

- The system pickers (photos, files, contacts, documents) and the share sheet
  give a program only what the person picks.
- `termios open` refuses links that run Shortcuts, install apps, open
  settings, or reach Termios, and opens other apps' links only with `-a`.
- `termios dialog` alerts are always titled "A Linux program asks", and
  `termios auth` shows "A Linux program asks:" before the reason.
- `termios install-ipa --via livecontainer` and `--via sidestore` show a
  native confirmation with the app's name, identifier, and checksum.
- Reading `/dev/location` needs `termios keepalive location-data on`, which is
  confirmed with a tap in Termios and lasts until the app quits.
- Every `termios secret get` asks for Face ID, Touch ID, or the passcode.
- While the microphone records, an alert with a Stop button stays on screen.
- iOS asks before the first use of the camera, microphone, speech
  recognition, location, and notifications.

## Capabilities and levels

A capability is one phone feature that the policy controls, and each has a
level: `off`, `ask` (every time), `session` (ask once, then allowed for a
while), or `always`. A `session` answer, **Allow All
Programs for Now**, lets every Linux program, not only the one that asked, do
the same thing without asking. The answer lasts until Termios goes to the
background (or the phone locks) or 15 minutes pass without it being used.

Some capabilities also have an allow-list, such as web hosts that may always
be opened. Examples of the defaults:

| Capability | Default | Covers |
|---|---|---|
| `info`, `haptic`, `say`, `notify`, `dialog` | always | Facts, vibration, speech, notifications, alerts. |
| `share`, `open-in` | always | The system sheet is the consent. |
| `open.web` | session | Opening web links. |
| `open.scheme` | off | Opening other apps' links; only listed schemes. |
| `shortcut` | ask | Running a Shortcut. |
| `clipboard.read` | session | Reading the clipboard. |
| `location` | off | Reading `/dev/location` and `termios location`. |
| `install.link` | ask | Installing through an installer's link; always needs authentication. |
| `admin` | ask | Administrator commands: `sudo` runs one command as `root` after Face ID, Touch ID, or the passcode. There is no "Always" and no "Ask once per session" level: every command asks. The prompt shows the whole command, the program that asks, whether the command was typed in a Termios tab, and whether that tab is the one on screen. Off: `sudo` asks for the Linux password (`doas`) instead; only then can the password make the user `root` ([Users and administrator commands](linux.md#users-and-administrator-commands)). Permissions apply to the whole Linux system, not per Linux user ([What the normal user cannot do](linux.md#what-the-normal-user-cannot-do)). |
| `photos`, `camera`, `contacts` | always | The system picker, or the shutter the user presses, is the consent. |
| `camera.capture` | off | Photos taken with no camera view and no shutter to press (`termios camera --capture`, `termux-camera-photo`), only while Termios is in front; a banner names the program while the camera is on. |
| `contacts.list` | off | The name and first phone number of every contact, without a picker (`termios contacts --all`, `termux-contact-list`). At `always`, every Linux program can read all your contacts without asking. |
| `record`, `speech`, `secret`, `auth` | ask | Recording (`termios record`, `termux-microphone-record`, and the microphone for `termios listen`), speech recognition, stored secrets, authentication requests. |
| `download`, `web.remote`, `preview.remote` | session | Downloads, and pages from the network; remembered hosts need no prompt. |
| `web.local`, `preview.local` | always | Pages served on this device, in a sheet or a scriptable web view. |
| `web.persistent` | off | `termios web open --persistent` and `termios preview -p`, whose pages have the sign-ins Termios keeps between sessions. |
| `net.listen` | off | Servers in Linux reachable from other devices ([below](#servers-reachable-from-other-devices)). |
| `shortcuts.run`, `shortcuts.jobs` | off | The Shortcuts actions that run Linux commands, and Queue Job, which queues a job for `termios jobd` ([Shortcuts](../SHORTCUTS.md)). |
| `midi` | ask | Listing, monitoring, and playing MIDI instruments connected to the phone. |
| `bluetooth` | off | Finding nearby Bluetooth LE devices and exchanging data with them (`termios ble`). The devices around the phone can reveal where it is. |
| `jit` | off | Running `tsc` and `esbuild` in the [JIT lane](../JIT_LANE.md), a hidden web view with a JIT (a compiler that generates machine code while the program runs). |
| `ssh.sign`, `ssh.key` | off | Signing with SSH keys kept in the Secure Enclave (the phone's separate processor for keys), and managing those keys ([Host bus](../HOST_BUS.md#ssh-key-agent)). |

The full table, with rate limits, is in the
[reference](../GUEST_POLICY.md#capabilities). Raising a capability to
`always`, adding to an allow-list where that grants more, and turning safe
mode off ask for Face ID, Touch ID, or the passcode; a phone without a passcode
cannot make those changes.

## Servers reachable from other devices

Linux programs use the phone's own network connections, so a server that
listens on every address, such as `python3 -m http.server` or a development
server started with `--host`, could be reached by anyone on the same Wi-Fi.
**Allow servers on the local network** (`net.listen`) is off by default.
While it is off, such a server listens on this phone only: it answers at
`http://127.0.0.1:PORT/` from the terminal, `termios preview`, and other apps
on the phone, and not at the phone's Wi-Fi or VPN address. A program that
asks for one of the phone's network addresses gets "Permission denied", and
the activity list shows the refusal. `termios serve -a`, `termios sshd setup
--listen wifi`, `vpn`, or `all`, and mosh need the setting on.

Turning the setting on, in Settings > Permissions, asks for Face ID, Touch ID,
or the passcode; a Linux program cannot turn it on, and safe mode turns it
off. When it goes off, `termios serve -a` stops at once. A server that a Linux
program started itself and that already listens on the network keeps listening
until the server is restarted, as the setting's footnote says.

## The consent prompt

A request at level `ask`, or `session` without
an earlier answer, opens the consent prompt: a Termios window above
everything else in the app, naming the capability, the target (such as the
web host), and the program that asked. Its buttons are **Deny**,
**Allow Once**, and, where offered, **Allow All Programs for Now** and
**Always Allow**. A program that keeps asking after a Deny is held back by the
prompt limit: three prompts at once, then one every 10 seconds.

**Always Allow** makes the change Settings > Permissions would make, and
allows the request: the capability's level becomes `always`, or, for a
capability with an allow-list (web hosts, link types, Shortcuts, preview,
web automation, and download hosts), this one target is added to the list as
`always`. Like that change in Settings, the button asks for Face ID, Touch ID,
or the passcode first. Settings > Permissions then shows the new level or
entry, where it can be set back.

The **Always Allow** button appears only where Settings allows `always`:
never for `sudo`, for a capability whose every use needs authentication, or
for a test request. It takes taps only 1.5 seconds after the prompt appears
or after any other touch, and it has a place of its own, never that of Deny
or Allow Once. An `always` entry for a web automation or preview host does
not cover a page with the saved sign-ins: such a request still asks, and
offers no Always Allow. When Always Allow could not change the setting (the
list is full, or safe mode came on) the request is allowed once, and the
activity list says so.

Where allowing needs Face ID, Touch ID, or the passcode, the Allow button goes
straight to that check. Every button ignores taps for the first 600
milliseconds after the prompt appears, the Allow buttons also for 600
milliseconds after any other touch, and a touch that began before the prompt
appeared never counts.
A prompt that appears within 3 seconds of the last one closing, for whatever
reason, says "A new request, right after the last one" and ignores taps for
its first 2 seconds.

The buttons sit at the bottom of the prompt, each in a place of its own that
is the same in every prompt, however long its text: Deny at the bottom (at the
left in landscape), then Allow Once or Confirm, Allow All Programs for Now,
and Always Allow. A button that a prompt does not offer leaves
its place empty. Return and Escape mean Deny, and
the prompt is withdrawn if Termios leaves the screen or nobody answers within
60 seconds. Termios asks for permission only in this window: never in the
terminal, and never in an alert titled by a Linux program.

`sudo` has a prompt of its own, titled "Run as administrator", with only
**Deny** and **Confirm**: Confirm goes straight to Face ID, Touch ID, or the
passcode, and Deny, or a cancelled authentication, refuses that one command;
the next `sudo` asks again
([Users and administrator commands](linux.md#users-and-administrator-commands)).

A prompt appears only at the levels `ask` and `session`. **Allow All Programs
for Now** appears only at `session`. At `ask`, you can answer **Allow Once**
or, where the prompt offers it, **Always Allow**. An **Allow All Programs for Now** answer ends when Termios goes
to the background (the phone locking included), after 15 minutes without such a
request, or with **Forget Session Permissions**. It is therefore expected that
a prompt comes back after each return to Termios. A level of `always`
in Settings > Permissions, or **Always Allow** on the prompt, stops the prompt
for good, and `off` refuses without asking.

A request refused at the prompt, or by a level of `off`, ends with exit status 5
(opening `/dev/clipboard` or `/dev/location` fails with "Permission denied").

While Termios is in the background no prompt can be shown, so a request that
would ask fails with exit status 3; this is what programs started by a
Shortcut or a job meet.

`termios permissions test CAPABILITY [TARGET]` shows the real prompt for a
test request, which grants nothing. It works only while **Test Requests** is
on in Settings > Permissions; that switch is off at every launch.

```sh
termios permissions                       # the policy as JSON
termios permissions open                  # open Settings > Permissions
termios permissions test open.web example.com
```

## Reviewing activity

Settings > Permissions > Activity lists the latest 200 requests the policy
decided since Termios started, with the time, capability, target, decision,
and the program's name as the program gives it. **Forget Session Permissions** withdraws every
"Allow All Programs for Now" answer.

## Safe mode

Safe mode is a switch in Settings > Permissions. Turning it on forgets
session permissions and switches off the location updates the keep-alive
uses, at once. While safe mode is on, the policy denies every request except
`info` and `haptic`. Switching it off needs Face ID, Touch ID, or the
passcode. A Linux program cannot turn it off; the switch is not in the iOS
Settings app either.

## Developer mode

The last section of Settings > Permissions holds the switches of
[developer mode](../DEVELOPER_MODE.md), for working on Termios from the
phone: **Developer Mode** keeps edits to the app's own guest scripts, and
**Terminal Page from the Guest** loads the terminal page from a folder Linux
programs can change. Both are off by default, each needs Face ID, Touch ID,
or the passcode to turn on, and safe mode turns both off. **Use the Bundled
Terminal Page** goes back to the app's own terminal page at once.

## What the policy cannot do

- Linux programs run in Termios's own process. A bug in the interpreter or
  its Linux system call layer defeats every check.
- The policy covers phone features, not the network or the guest's own
  files: any Linux program can read what another stored in the guest and send
  it anywhere.
- Servers in the guest can be reached by other apps on the phone, and from
  the network while **Allow servers on the local network** is on.
- A prompt shows what a program asks for, not why. Program names in prompts
  and in the activity list are chosen by the programs.
