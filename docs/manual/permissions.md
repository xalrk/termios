# Permissions and safe mode

Part of the [TermiOS manual](README.md). [Guest permission policy](../GUEST_POLICY.md)
is the reference. The policy core and broker are tested on Linux and macOS in
CI; the settings screen, prompts and Keychain storage are not yet verified on
a device.

## Why there is a policy

Linux programs can reach the phone through the `termios` commands and the
`/dev/clipboard` and `/dev/location` devices. Some programs read untrusted
text, such as web pages, issues or a package's install script, and could be
steered into using those commands. The permission policy is TermiOS's way of
deciding, outside the guest, which of those requests go ahead. A Linux
program, even one running as `root`, cannot read or change the decision.

## What is in place on this version

| Part | State |
|---|---|
| Settings > Permissions: a level for each capability, allow-lists, safe mode, the activity list | In place. |
| `termios-permissions`: print the policy as JSON, open the settings, send a test request | In place. |
| Storage of the policy in the iOS Keychain, outside the guest | In place. |
| Linux programs can mount only folders inside the app's Documents folder with `mount -t real` | In place. |
| Linux programs can change only appearance settings and the key bar through `/proc/ish/defaults` | In place. |
| Each `termios` command asking the policy before it acts, the consent prompt for real requests, exit status 5 | Planned. Each command has a marked place for the check; until it is connected, the levels in Settings do not stop any command, and safe mode does not either. |

Until the checks are connected, these protections apply whatever the
settings say:

- The system pickers (photos, files, contacts, documents) and the share sheet
  give a program only what the person picks.
- `termios open` refuses links that run Shortcuts, install apps, open
  settings or reach TermiOS, and opens other apps' links only with `-a`.
- `termios dialog` alerts are always titled "A Linux program asks", and
  `termios auth` shows "A Linux program asks:" before the reason.
- `termios install-ipa --via livecontainer` and `--via sidestore` show a
  native confirmation with the app's name, identifier and checksum.
- Reading `/dev/location` needs `termios keepalive location-data on`,
  confirmed with a tap in TermiOS, and lasts until the app quits.
- Every `termios secret get` asks for Face ID, Touch ID or the passcode.
- While the microphone records, an alert with a Stop button stays on screen.
- iOS asks before the first use of the camera, microphone, speech
  recognition, location and notifications.

## Capabilities and levels

Each capability has a level: `off`, `ask` (every time), `session` (ask once,
then allowed until TermiOS quits) or `always`. Some capabilities also have an
allow-list, such as web hosts that may always be opened. Examples of the
defaults:

| Capability | Default | Covers |
|---|---|---|
| `info`, `haptic`, `say`, `notify`, `dialog` | always | Facts, vibration, speech, notifications, alerts. |
| `share`, `open-in` | always | The system sheet is the consent. |
| `open.web` | session | Opening web links. |
| `open.scheme` | off | Opening other apps' links; only listed schemes. |
| `shortcut` | ask | Running a Shortcut. |
| `clipboard.read` | session | Reading the clipboard. |
| `location` | off | Reading `/dev/location`. |
| `install.link` | ask | Installing through an installer's link; always needs authentication. |
| `web`, `camera`, `photos`, `contacts`, `record`, `secret`, `download` | ask | Defaults to be settled when each command is reviewed. |

The full table, with rate limits, is in the
[reference](../GUEST_POLICY.md#capabilities). Raising a capability to
`always`, adding to an allow-list where that grants more, and turning safe
mode off ask for Face ID, Touch ID or the passcode; a phone without a passcode
cannot make those changes.

## The consent prompt

Once the checks are connected, a request at level `ask`, or `session` without
an earlier answer, opens the consent prompt: a TermiOS window above
everything else in the app, naming the capability, the target (such as the
web host) and the program that asked. Its buttons are **Deny**, **Allow
Once** and, where offered, **Allow for This Session**. The Allow buttons
ignore taps for the first 600 milliseconds, Return and Escape mean Deny, and
the prompt is withdrawn if TermiOS leaves the screen or nobody answers within
60 seconds. TermiOS asks for permission only in this window: never in the
terminal, and never in an alert titled by a Linux program.

`termios-permissions test CAPABILITY [TARGET]` shows the real prompt for a
test request, which grants nothing. It works only while **Test Requests** is
on in Settings > Permissions; that switch is off at every launch.

```sh
termios-permissions                       # the policy as JSON
termios-permissions open                  # open Settings > Permissions
termios-permissions test open.web example.com
```

## Reviewing activity

Settings > Permissions > Activity lists the latest 200 requests the policy
decided since TermiOS started, with the time, capability, target, decision
and the program's name as the program gives it. On this version only test
requests appear there. **Forget Session Permissions** withdraws every
"Allow for This Session" answer.

## Safe mode

Safe mode is a switch in Settings > Permissions. Turning it on forgets
session permissions and switches off the location updates the keep-alive
uses, at once. Once the checks
are connected, it denies every request except `info` and `haptic`. Turning it
off needs Face ID, Touch ID or the passcode. A Linux program cannot turn it
off; the switch is not in the iOS Settings app either.

## What the policy cannot do

- Linux programs run in TermiOS's own process. A bug in the interpreter or
  its Linux system call layer defeats every check.
- The policy covers phone features, not the network or the guest's own
  files: any Linux program can read what another stored in the guest and send
  it anywhere.
- Servers in the guest can be reached by other apps on the phone, and from
  the network when bound to `0.0.0.0`.
- A prompt shows what a program asks for, not why. Program names in prompts
  and in the activity list are chosen by the programs.
