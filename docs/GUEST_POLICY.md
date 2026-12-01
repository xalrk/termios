# Guest permission policy

Programs in the Linux guest reach phone features through the
[guest commands](GUEST_COMMANDS.md) and the `/dev/clipboard` and
`/dev/location` devices. Some of those programs read untrusted content: an
agent program steered by text in a web page, an issue or a tool result uses
the commands exactly as documented, and a malicious package calls them
directly. TermiOS therefore decides natively, outside the guest, which
requests go ahead. The guest can neither read nor change that decision.

The parts:

| File | Role |
|---|---|
| `app/GuestPolicyCore.c` | Decision logic in plain C: capability table, levels, allow-lists, session grants, rate limits, URL canonicalisation and display escaping. |
| `app/GuestPolicy.m` | The broker: the entry point, Keychain storage, locking, the activity log calls and the realfs mount policy. |
| `app/GuestConsent.m` | The native consent prompt and device owner authentication. |
| `app/GuestActivity.m` | The activity log and the phone-action indicator. |
| `app/GuestPolicyViewController.m` | Settings, allow-lists and the activity list. |
| `app/GuestPermissionsCommand.m` | `termios-permissions`. |

## The broker

Every guest command passes the broker before it acts, in one of two ways.
The command dispatcher looks the command up in `app/GuestCommandPolicy.c`
before it runs the handler:

- **No capability:** `termios version`, `help` and `permissions`.
- **Checked by the dispatcher:** most commands. The dispatcher asks for the
  row's capability with the command line as the prompt's detail. Commands
  with actions (`keepalive`, `web`) are looked up per action; for
  `web open` and `web goto` the destination URL's host is the target, on
  every navigation.
- **Checked by the handler:** `open`, `preview`, `shortcut`, `install-ipa` and
  `dialog`, which know a target the dispatcher cannot see (host, scheme,
  Shortcut name, the bundle identifier parsed from the package).

A command or action without a row is refused with status 5, so a new command
cannot run unchecked. The unit test `tests/policy/command-coverage.c` reads
every command table and registration in `app/`, fails for a command without a
row, and fails while any `// Permission check point:` note remains in a
handler. A handler-checked command that succeeds without asking the broker is
logged in the activity list as an unchecked command.

Handlers that check themselves call one function after parsing their
arguments and before they act:

```objc
int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_SHORTCUT, shortcut, preview);
if (denied)
    return denied;
```

The capability names the feature. The target is the part of the request that
allow-lists and session grants are keyed on: the host for web links, the
scheme for other apps' links, the Shortcut name. The detail is shown in a
prompt: the full URL, an input preview, a file name and size. Helpers build
these for URLs (`guest_policy_check_open_url`, `guest_policy_check_preview_url`),
Shortcuts and files. The URL helpers return the canonical URL, which is the URL
the prompt showed and the one to open.

On this revision the handlers do not call the broker yet: each marks where
the call belongs with a `Permission check point` comment, so the levels below
are stored and shown in settings but no command is refused by them, and status
5 is reserved. The settings screen, safe mode switch, `termios-permissions`,
test requests, the mount policy and the preference restrictions described in
[Host folders and preferences](#host-folders-and-preferences) are active.

A denied request makes the command exit with status 5 ("denied by policy")
and print `NAME: denied by policy (CAPABILITY TARGET: REASON)` on stderr.
Programs should not retry a status 5 in a loop: the broker answers repeated
requests from its cooldown and rate limits without asking again.

The clipboard and location are device nodes, so a denial cannot be an exit
status there: opening `/dev/clipboard` for reading or writing, or
`/dev/location`, fails with `EACCES`. `termios clipboard get|set` asks for the
same capabilities and exits 5 when denied. OSC 52 clipboard writes from terminal output need
`clipboard.write`, and links tapped in the terminal follow `open.web` with the
real target in the prompt. `termios keepalive location-data on` asks for
`location`; the keep-alive status then reports what the policy allows.

## Capabilities

Levels, from the most restrictive: `off`, `ask` (every time), `session` (ask
once, then allowed until TermiOS quits; per target where the capability has
targets) and `always`.

| Capability | Coarse name | Default | Other levels | Allow-list | Notes |
|---|---|---|---|---|---|
| `info` | `info` | always | off | | Stays on in safe mode. |
| `haptic` | `haptic` | always | off | | 10 per second. Stays on in safe mode. |
| `say` | `say` | always | off | | |
| `notify` | `notify` | always | off | | 5 at once, 30 per hour. |
| `dialog` | `dialog` | always | off | | One at a time; after 3 cancelled dialogs within a minute, none for 60 seconds. |
| `share` | `share` | always | off | | The system sheet is the consent. |
| `open-in` | `open-in` | always | off | | The system menu is the consent. |
| `open.web` | `open` | session | ask, off | hosts: always, off | One open every 3 seconds. |
| `open.scheme` | `open` | off | | schemes: ask, always | Only listed schemes; hard-denied schemes cannot be listed. One every 3 seconds. |
| `shortcut` | `shortcut` | ask | off | names: always, ask, off | The prompt shows the name and the first 200 characters of the input. |
| `clipboard.read` | `clipboard` | session | ask, always, off | | iOS may also show its paste prompt. |
| `clipboard.write` | `clipboard` | always | off | | Logged. |
| `location` | `location` | off | session, always | | Separate from keep-alive. |
| `keepalive` | `keepalive` | session | always, off | | |
| `preview.local` | `preview` | always | off | | Loopback hosts: 127.0.0.0/8, ::1, 0.0.0.0, localhost. |
| `preview.remote` | `preview` | session | off | hosts: always, off | Every other host. |
| `install.link` | `install-ipa` | ask | off | | Every install needs Face ID, Touch ID or the passcode; `always` does not exist. |
| `automation` | `automation` | off | session | | Each session needs authentication. |

`always` for `open.web` hosts, `open.scheme` schemes, `shortcut` names,
`clipboard.read`, `location`, `keepalive` and `preview.remote` hosts needs
Face ID, Touch ID or the device passcode when it is set. The prompt offers
"Allow for this session" for `open.web`, `clipboard.read`, `location`,
`keepalive`, `preview.remote` and `automation`; for the others it offers only
"Allow once".

The newer subcommands have rows with provisional defaults, until each
subcommand's review settles them:

| Capability | Coarse name | Default | Other levels | Subcommands |
|---|---|---|---|---|
| `web` | `web` | ask | session, always, off | `termios web` |
| `auth` | `auth` | ask | session, always, off | `termios auth` |
| `secret` | `secret` | ask | session, always, off | `termios secret` |
| `photos` | `pick` | ask | session, always, off | `termios pick` |
| `camera` | `camera` | ask | session, always, off | `termios camera`, `termios scan` |
| `contacts` | `contacts` | ask | session, always, off | `termios contacts` |
| `speech` | `listen` | ask | session, always, off | `termios listen` |
| `record` | `record` | ask | session, always, off | `termios record` |
| `download` | `download` | ask | session, always, off | `termios download` |
| `vision` | `vision` | always | off | `termios ocr`, `termios barcode` |
| `torch` | `torch` | always | off | `termios torch` |
| `brightness` | `brightness` | always | off | `termios brightness` |
| `audio` | `audio` | always | off | `termios audio` |
| `sensor` | `sensor` | session | ask, always, off | `termios sensor` |
| `network` | `network` | always | off | `termios network` |

For these, `always` on a capability whose default is not `always` needs
authentication, and the prompt offers "Allow for this session".

Commands whose system picker, sheet or the user's own choice is the consent,
and newer actions:

| Capability | Coarse name | Default | Other levels | Uses |
|---|---|---|---|---|
| `files.pick` | `files` | always | off | `termios files` copying in |
| `files.mount` | `files` | always | off | `termios files --in-place` and `--git`, `termios mounts` |
| `files.export` | `export` | always | off | `termios export` |
| `quicklook` | `quicklook` | always | off | `termios quicklook` |
| `busy` | `busy` | always | off | `termios keepalive job begin` (`termios-busy`) |
| `notify.ask` | `notify` | always | off | `termios notify --ask` |
| `web.local` | `web` | always | off | `termios web open` and `goto` to loopback hosts |
| `web.remote` | `web` | session | off; hosts: always, off | `termios web open` and `goto` to other hosts, per host |
| `serve` | `serve` | always | off | `termios serve`; guest programs can listen on sockets themselves |

`termios facts` uses `info`, and `termios clipboard get` and `set` use
`clipboard.read` and `clipboard.write`. The other `termios web` actions use
`web`, and each also checks the page the session shows at that moment like a
navigation to it, since pages navigate by themselves. `termios keepalive on`, `mode`,
`set` and `schedule` use `keepalive`; `off`, `status` and the reports need
nothing; `memory watch` signals a guest process, which the guest could do
itself. `termios listen` from the microphone also needs `record`. Files
received from other apps (share sheet, drag and drop, Open In) need no
prompt, since the user sends them, and are logged in the activity list.

Files folders are mounted only after the user picks them in the system
document picker, which is the consent; guest programs cannot mount other host
folders (see [Host folders and preferences](#host-folders-and-preferences)).

### Hard-denied URL schemes

No setting opens these schemes by link: `shortcuts`, `workflow`,
`livecontainer`, `livecontainer2`, `livecontainer3`, `sidestore`, `altstore`,
`itms-services`, `itms-beta`, `prefs`, `app-prefs`, `termios`, `ictrl`,
`file`, `javascript`, `data`, `blob`, `about`. Shortcuts and installs go only
through `termios shortcut` and `termios install-ipa`, which have their own
capabilities.

### URL canonicalisation

Before a URL reaches a prompt or the system, the broker rewrites it into one
unambiguous form and refuses what it cannot make unambiguous:

- user information (`https://good.example@evil.example/`) is refused;
- backslashes, spaces and controls in the host are refused, and controls
  anywhere;
- host names are lowercased, percent-decoded and converted to ASCII, with
  international names in punycode (`xn--…`); the prompt marks them as
  international domain names;
- bidirectional, zero-width and other invisible characters in a host are
  refused; elsewhere in the URL they are percent-encoded;
- numeric IPv4 forms (`2130706433`, `0x7f.1`, `0177.0.0.1`, `127.1`) become
  dotted quads, as browsers read them;
- default ports are dropped and bytes RFC 3986 does not allow in a path,
  query or fragment are percent-encoded;
- the result must parse with `NSURL` to the same scheme and host.

## Prompts

A prompt is shown when the level is `ask`, or `session` without a grant yet.

- **Own window.** The prompt is a custom view controller in its own
  `UIWindow` above the app's windows, at alert level plus 100. Guest sheets
  and alerts are presented from the main window, below it.
- **Native fields only.** It shows the capability and its description, the
  target in large bold type (the host for links), the detail in monospace,
  notes for international names, plain http, authentication and test
  requests, and the requesting process as the program names itself. Guest
  text is escaped (controls and bidirectional or invisible characters appear
  as `\u{202E}`) and long text is cut in the middle.
- **Buttons.** Deny, Allow Once and, where offered, Allow for This Session.
  Return and Escape mean Deny; Return never means Allow.
- **Inert Allow.** The Allow buttons accept taps only after the prompt has
  been visible for 600 ms with the app active, and again 600 ms after the app
  becomes active.
- **Foreground only.** No prompt is shown while TermiOS is not active in the
  foreground, and a prompt is withdrawn (denied) when the app moves to the
  background. A prompt waits at most 60 seconds; Ctrl-C on the requesting
  command withdraws it.
- **Above the terminal's own UI.** The window level is above the main
  window and everything presented in it, including the compose box, the find
  bar, the key bar and its editor. The prompt's window becomes the key window
  and its controller the first responder, which takes the software keyboard
  and anything attached to it off the screen; the card is also laid out above
  the keyboard layout guide in case a keyboard stays. Only the prompt's own
  buttons, a timeout, cancellation of the command or the app leaving the
  foreground close it; when it closes, the previous key window becomes key
  again. Windows that other code adds above the main window must stay below
  alert level plus 100.
- **One at a time.** Prompts are shown one after another. At most three
  prompts can open in a burst, then one per 10 seconds; a request beyond that
  is denied without a prompt. After the user denies a target, or does not
  answer, the same target is denied without a prompt for 30 seconds.
- **Authentication.** Persistent grants made in settings, turning safe mode
  off, every install and every automation session need device owner
  authentication (`LAPolicyDeviceOwnerAuthentication`). A device without a
  passcode cannot make them. Face ID shows no text and needs no deliberate
  act, so authentication always follows the tap on Allow in this prompt and
  never stands in for it; its reason names the capability and target for
  Touch ID and the passcode screen.

Guest UI is shown one sheet or alert at a time (exit status 6 for a second
one). A consent prompt does not take part in that order: it may appear while
a guest sheet is open, above it, and a guest sheet requested while a prompt
is open goes to the main window, below the prompt: the window lookups for
guest UI (`app/GuestSupport.m`) and for the inbound-files notice skip the
prompt's and the indicator's windows (`guest_policy_owns_window()`). Sheets
that present outside the one-at-a-time order, such as the `termios web`
session sheet, still present from the main window, and closing them dismisses
only what that window presented, so they cannot cover or close the prompt.

TermiOS asks for permission only in this prompt, never in the terminal and
never in an alert titled by a Linux program.

## Storage

The policy is one Keychain generic-password item (service `guest-policy`,
account `policy`) holding JSON, with
`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`, in the app's own access
group (its `application-identifier` entitlement). Nothing about the policy is
stored in `NSUserDefaults` or in any file.

- No item: the table defaults.
- An item that exists but cannot be read or parsed: safe mode, retried every
  30 seconds, since the item may have held stricter settings.
- A change that cannot be saved applies until TermiOS quits, and settings say
  so.
- Re-signing TermiOS under another team changes its access group, so the
  policy returns to the defaults.
- TermiOS has to run as a standalone app. Inside LiveContainer it would share
  a keychain and a container with other apps.

Session grants, cooldowns, rate limits and the activity log are kept in
memory and end when TermiOS quits.

## Safe mode

A switch in settings, stored in the Keychain item. While it is on, every
request except `info` and `haptic` is denied (`termios info`, `facts`,
`permissions`, `version` and `help` keep working), and Files folders are not
mounted at launch. Safe mode disables the keep-alive through its coordinator
(`keepalive_set_disabled`), at launch too: every location, audio and
continued-processing hold is released and location data for programs is
withdrawn; leaving safe mode restores the user's keep-alive settings. Turning
safe mode on also forgets session grants, and turning it off needs device
owner authentication. It is deliberately absent from the Settings app, whose values
live in `NSUserDefaults`.

## Activity and the indicator

The broker records the latest 200 requests with time, capability, target,
decision and the requesting process. Settings, Permissions, Activity lists
them. Allowed requests that reach outside TermiOS flash a short strip at the
top of the screen, outside the terminal; tapping it opens the activity list.
Other code shows the same strip with `guest_activity_flash()`.

## termios-permissions

```sh
termios-permissions            # print the policy as JSON (also: show)
termios-permissions open       # open the settings; exits when they close
termios-permissions test CAPABILITY [TARGET [DETAIL]]
```

The command cannot change the policy. `open` presents the native settings,
which ignore taps for 600 ms so a program cannot time them under the user's
finger, and follows the guest UI rules (status 3 in the background, 6 while
another sheet is open). `test` sends one request through the broker with the
real decision and the real prompt, marked as a test; it grants and records
nothing except an activity entry, and works only while Test Requests is on in
settings (off at every launch). It prints
`{"capability", "target", "allowed", "prompted", "reason"}` and exits 0 or 5.

### JSON interface (schema 1)

The output is one JSON object, a stable interface for tools that decide which
phone features to offer:

```json
{
  "schema": 1,
  "safe_mode": false,
  "storage": "keychain",
  "denied_exit_status": 5,
  "hard_denied_schemes": ["shortcuts", "..."],
  "capabilities": {
    "open": "session",
    "open.web": {"level": "session", "setting": "session", "levels": ["off", "ask", "session"],
                 "title": "Open web links", "allow": {"github.com": "always"}},
    "open.scheme": {"level": "off", "setting": "off", "levels": ["off"], "title": "...", "allow": {}},
    "clipboard": "session",
    "info": {"level": "always", "setting": "always", "levels": ["off", "always"], "title": "..."}
  }
}
```

- `capabilities` maps a name to a level string or to an object with a
  `level` string. The level vocabulary is `off`, `ask`, `session` and
  `always`.
- Every capability in the table appears under its own name with an object.
  `level` is what a request meets before its target is known: `off` in safe
  mode; for `open.scheme`, the most permissive listed scheme. `setting` is the
  stored level. `allow` holds the allow-list where the capability has one.
- Coarse names (`open`, `clipboard`, `preview`, `install-ipa`, `pick`,
  `listen`, `files`, `export`) appear as level strings: the most restrictive
  level among their capabilities that are not `off`, or `off` when all of
  them are. A client that sees `off` can leave the
  feature out entirely.
- `storage` is `keychain`, `defaults`, `unreadable` or `unsaved`.
- New fields and names may be added within schema 1; a change of meaning
  raises `schema`.

## Host folders and preferences

**The rule.** The app never reads back, follows links in, or trusts anything
inside a directory the guest can write. What the guest can write it can also
replace with a symbolic link, a FIFO, a device node or malformed data, and the
filesystem does not enforce read-only mounts. Data the app needs again goes
where the guest cannot reach it: the Keychain for the permission policy,
memory for session grants and the activity log, and app directories that are
never mounted.

**Guest mounts.** The app sets `realfs_guest_mount_policy` at startup to
refuse every `mount -t real` from a guest program with `EPERM`, logged in the
activity list, including the app's Documents folder (shared with a computer
through file sharing; the Files app does not show it), since the app reads
`Documents/themes` at launch. The check runs on the directory actually
opened, after symbolic links and `..` are resolved. Folders reach the guest
only through the Files picker (`mount -t ios`, `termios files --in-place`),
where the user chooses them. The command-line build sets no policy and mounts
any directory as before.

**App mounts.** Mounts the app makes itself do not pass the guest policy.
Each one is listed here and in `tests/policy/command-coverage.c`, which fails
when code in `app/` mounts anything else:

| Mount | Guest path | What the app reads back |
|---|---|---|
| The root filesystem (`roots/NAME/data`) | `/` | Files the app installs and later reads: command placeholders and scripts in `/usr/local/bin`, `/etc/resolv.conf`; these readers must refuse links, FIFOs and devices. The metadata database sits outside the mounted directory. |
| `/proc`, `/dev/pts` | | Nothing; virtual filesystems. |
| Folders picked in Files | where the user chose | Nothing. |
| `Library/Application Support/TermiOS/run` | `/run/termios` | Today the keep-alive journal and notification answers; it is being changed to an export the app writes and never reads (see docs/BACKGROUND.md). |

**Preferences.** `/proc/ish/defaults` and `/proc/ish/.defaults` stay readable,
but a guest program can write or remove only the appearance keys
`font_family` (up to 512 characters), `font_size` (1 to 72), `theme`,
`color_scheme`, `cursor_style` and `blink_cursor`, and `key_bar`, the key bar
layout, which the app validates when it loads it. The boot and launch commands, the hostname, the status bar
setting, mount bookmarks, the default root and every other key are read-only
for the guest (`EACCES`).

Other ways a guest program names host paths:

| Route | State |
|---|---|
| `/proc/ish/documents` | Prints the Documents path; information only, since guest programs cannot mount it. |
| `/proc/mounts`, `/proc/self/fd` links | Can show host paths of mounts; information only. |
| Mount options | No filesystem reads a host path from them. |
| Bind mounts (`MS_BIND`) | Refused by `mount(2)`; the app's own bind mounts come from the document picker. |
| Guest command arguments | Built-in commands receive guest paths and open them through the guest filesystem. |
| Native program arguments | Bundled native programs use the legacy contract: an argument beginning with `/` becomes a host path without resolving `..`, so `/../../Library` names a folder outside the root. Normalising in `exec_handler` (`kernel/native_offload.c`) closes this. |
| `ioctl` | No realfs ioctl takes a path. |
| Unix sockets | Bound to app-chosen names under `tmp`, never to guest-supplied host paths. |

## Impossible regardless of settings

- A guest program changing the policy, safe mode or session grants.
  `termios-permissions` only prints, opens the native settings and runs test
  requests that grant nothing.
- Opening a hard-denied scheme by link.
- A grant from anything but a tap on the native prompt or settings, or
  device owner authentication where required.
- A prompt or grant while TermiOS is not active in the foreground.
- An install without native confirmation and authentication.
- A `termios://` link starting an action or granting anything.

## Residual risks

- The guest is interpreted by TermiOS in the same process. A bug in the
  interpreter or the emulated kernel defeats every native check.
- Any guest program can read credentials stored in the guest and send them
  over the network; the policy covers phone features, not the network.
- Guest servers are reachable from other apps on loopback, and from the local
  network when bound to `0.0.0.0`.
- Text from previews, Shortcuts and the clipboard can carry instructions for
  agent programs. An allowed Shortcut does whatever it was built to do.
- Prompts show what the program asks for; they cannot show why. A prompt
  that names the right host can still serve a phishing flow, such as a
  device-code sign-in started by someone else.
- Process names in prompts and the log are chosen by the programs.
- Inside a mounted Files folder, a program that swaps a
  directory for a symbolic link while TermiOS opens a path below it can reach
  a file outside the folder, such as the copy `termios install-ipa` serves from
  the app's `tmp`: the host follows symbolic links in path
  components, and iOS 15 has no `O_RESOLVE_BENEATH`.
- A page in `termios web` can navigate by itself (links, redirects, scripts)
  without a prompt; the next command on that session asks for the new host.
  `termios download` follows redirects without asking.
- Another app can register the `termios` scheme and receive Shortcut results.
- The location arrow is the only system signal for keep-alive.

## Not yet verified on a device

The core and the broker are tested on Linux and macOS, and the app builds in
CI; nothing here has run on an iPhone yet. Still to check: that the Keychain
item persists across launches and returns to the defaults after re-signing
under another team; the access group the signed app actually gets; Face ID,
Touch ID and passcode prompts under development signing; the consent window
above an open guest sheet and above the keyboard; Return and Escape on a
hardware keyboard; and the 600 ms inert period after returning from Control
Center.
