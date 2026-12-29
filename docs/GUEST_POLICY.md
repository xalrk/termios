# Guest permission policy

Termios decides which requests for phone features from programs in the Linux
guest go ahead. It decides natively, outside the guest, and the guest can
neither read nor change that decision. Programs make these requests through the
[guest commands](GUEST_COMMANDS.md) and the `/dev/clipboard` and
`/dev/location` devices.

The check is needed because some of those programs read untrusted content. An
agent program steered by text in a web page, an issue, or a tool result uses
the commands exactly as documented, and a malicious package calls them
directly.

The decision belongs to the Linux system as a whole: it does not depend on
which Linux user a program runs as. Within the guest, the normal user is
separated from `root` by the kernel's Linux permission checks and by `sudo`
asking for each command ([What the normal user cannot do](manual/linux.md#what-the-normal-user-cannot-do)).

These files implement the policy:

| File | Role |
|---|---|
| `app/GuestPolicyCore.c` | Decision logic in plain C: capability table, levels, allow-lists, session grants, rate limits, URL canonicalisation, and display escaping. |
| `app/GuestPolicy.m` | The broker: the entry point, Keychain storage, locking, the activity log calls, and the mount policy for realfs (host folders mounted in the guest). |
| `app/GuestConsent.m` | The native consent prompt and device owner authentication. |
| `app/GuestActivity.m` | The activity log and the notice for security warnings. |
| `app/GuestPolicyViewController.m` | Settings, allow-lists, and the activity list. |
| `app/GuestPermissionsCommand.m` | `termios permissions`. |

## The broker

The broker is the part of the app that decides each request, and every guest
command passes it before it acts. The command dispatcher looks the command up in
`app/GuestCommandPolicy.c` before it runs the handler. The row it finds there
says which capability (the permission for one feature) the command needs, if
any, and who checks it:

- **No capability:** `termios version`, `help`, and `permissions`.
- **Checked by the dispatcher:** commands with one capability whatever their
  arguments. The dispatcher asks for the row's capability with the command
  line as the prompt's detail. It reads no other argument, except the usage
  test the handlers use themselves (`-h` or `--help` as the first argument),
  so it cannot disagree with the handler about what the command does.
- **Checked by the handler:** `open`, `preview`, `shortcut`, `install-ipa`,
  `dialog`, `clipboard`, `auth`, `secret`, `download`, and the actions of
  `keepalive` and `web`, whose capability or target depends on their
  arguments (host, scheme, Shortcut name, or the bundle identifier parsed from
  the package). The handler checks the value it acts on, after parsing.

A command without a row is refused with status 5, so a new command cannot run
unchecked. The unit test `tests/policy/command-coverage.c` reads every command
table and registration in `app/`, fails for a command without a row or for an
action a handler offers that its row does not list, and fails while any
"permission check point" note remains in the sources. A handler-checked
command that runs every time and ends without asking the broker is logged in
the activity list as an unchecked command.

Handlers that check themselves call one function after parsing their
arguments and before they act:

```objc
int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_SHORTCUT, shortcut, preview);
if (denied)
    return denied;
```

The capability names the feature. The target is the part of the request that
allow-lists and session grants are keyed on: the host for web links, the
scheme for other apps' links, or the Shortcut name. The detail is what a prompt
shows about the request: the full URL, an input preview, or a file name and
size.

Helpers build the target and the detail for URLs (`guest_policy_check_open_url`,
`guest_policy_check_preview_url`, `guest_policy_check_web_url`,
`guest_policy_check_download_url`), Shortcuts, and files. The URL helpers return
the canonical URL, which is the URL the prompt showed and the one to open, load,
or download. A detail made of several fields goes through
`guest_policy_check_rows`, which shows one labelled row per field, so one long
field cannot imitate the next.

Exit statuses of a request that did not go through:

| Status | Meaning | What a program does |
|---|---|---|
| 5 | Denied by policy or by the user (`NAME: denied by policy (CAPABILITY TARGET: REASON)`). | Stop; do not retry in a loop. |
| 3 | Termios could not ask: not in the foreground, or no prompt was possible. | Retry when the user is back. |
| 4 | Nobody answered the prompt within 60 seconds. | Retry later or tell the user. |
| 6 | Busy: another prompt stayed open, or another dialog is open. | Retry shortly. |
| 7 | Rate limit or prompt limit; stderr names the wait (`try again in N s`). | Retry after the wait. |
| 1 | Cancelled with Ctrl-C or a signal. | |

Waits of up to 10 seconds for a rate or prompt token are waited out inside the
request, so two quick `termios open` calls both succeed. A system alert (a
permission request from iOS, Control Center, a call banner) leaves Termios
inactive for a moment; a prompt waits up to 5 seconds for it to become active
again before it answers 3.

The clipboard and location are device nodes, so a denial cannot be an exit
status there: opening `/dev/clipboard` for reading or writing, or
`/dev/location`, fails with `EACCES`. `termios clipboard get|set` asks for the
same capabilities and exits 5 when denied. OSC 52 clipboard writes from terminal output need
`clipboard.write`, and links tapped in the terminal follow `open.web` with the
real target in the prompt. Every open of `/dev/clipboard` that can read asks
for `clipboard.read`, whatever its other flags. `termios keepalive location-data on` asks for
`location`; the keep-alive status then reports what the policy allows.

## Capabilities

Each capability has a level. From the most restrictive, the levels are `off`,
`ask` (every time), `session` (ask once, then allowed for a while; per target
where the capability has targets), and `always`.

A session grant ("Allow All Programs for Now" on the prompt) covers every
guest program, not only the one that asked. It ends when Termios goes to the
background (including when the phone locks) or when it has not been used for
15 minutes, whichever comes first (`GUEST_SESSION_IDLE_SECONDS` in
`app/GuestPolicyCore.h`); the next request asks again. A check that a
standing use is still allowed, such as the host bus clipboard notices, does
not count as a use. The prompt states next to the button that the grant covers
every program and how long it lasts.

The prompt has one refusal, "Deny". After a denial, the 30-second cooldown
described below applies, and a program that keeps asking after that
is held back by the prompt rate limit. (The policy core still supports a "hold"
that refuses without a prompt, `GUEST_ANSWER_HOLD`, but the prompt no longer
offers it.) `sudo` (`admin`) has no cooldown: its prompt offers
only Deny and Confirm, and a refusal of any kind refuses that one command and
leaves no hold and no cooldown (`confirm_only` in `app/GuestPolicyCore.h`).
The prompt limit below still applies to `sudo`.

"Always Allow" on the prompt allows the request and makes the change that
Settings offers (`guest_policy_always_change` and `guest_policy_set_always`).
For a capability without an allow-list whose levels include `always`, the change
is the level `always`. For a capability with an allow-list, it is an `always`
entry for the request's target, since Settings offers `always` there per target
only (the capability's own level stays). The button is never offered for a
capability marked `confirm_only` (`admin`), `auth_every_use`, or
`session_scoped`, for a target no setting can allow, or for a test request.

This change needs device owner authentication exactly when the same change in
Settings does (`guest_policy_change_needs_auth`), which is always the case for a
raise, so the button goes to Face ID, Touch ID, or the passcode first. The
broker then applies the change to the policy in force, under its lock, and
saves it. If safe mode came on meanwhile or the list is full, the request is
allowed once and nothing is stored, and the activity entry says so (and says
when the change could not be saved and lasts until Termios quits). Otherwise the
activity list shows "always allowed by the user", and Settings shows the new
level or entry. "Always Allow" takes taps only after 1.5 s and has a slot of its
own (see the prompt below).

A request for a page with the saved sign-ins (`termios web open --persistent`,
`termios preview -p`) treats an `always` host entry as `ask` and offers no
Always Allow (`guest_policy_decide_signed_in`): an entry made for a page without
sign-ins never covers one with them.

| Capability | Coarse name | Default | Other levels | Allow-list | Notes |
|---|---|---|---|---|---|
| `info` | `info` | always | off | | Stays on in safe mode. |
| `haptic` | `haptic` | always | off | | 10 per second; `-d` vibrations last at most 5 seconds. Stays on in safe mode. |
| `say` | `say` | always | off | | `termios say`, `termios voices`, and `termios media` (playing the program's own audio files). |
| `notify` | `notify` | always | off | | 5 at once, 30 per hour. |
| `dialog` | `dialog` | always | off | | One at a time (status 6 for a second); 5 at once, 10 per minute; after 3 cancelled dialogs within a minute, none for 60 seconds (status 7). Also `termios toast`, which shows no dialog but is refused in the same way: status 6 while a dialog is open, status 7 during the back-off, and the same rates. |
| `share` | `share` | always | off | | The system sheet is the consent. |
| `open-in` | `open-in` | always | off | | The system menu is the consent. |
| `open.web` | `open` | session | ask, off | hosts: always, off | One open every 3 seconds. |
| `open.scheme` | `open` | off | | schemes: ask, always | Only listed schemes; hard-denied schemes cannot be listed. One every 3 seconds. `termios sms` asks for `sms`, as an `sms:` link does. |
| `shortcut` | `shortcut` | ask | off | names: always, ask, off | The prompt shows the name and the first 200 characters of the input. |
| `clipboard.read` | `clipboard` | session | ask, always, off | | iOS may also show its paste prompt. |
| `clipboard.write` | `clipboard` | always | off | | Logged. |
| `location` | `location` | off | session, always | | `/dev/location` and `termios location`. Separate from keep-alive. |
| `keepalive` | `keepalive` | session | always, off | | |
| `preview.local` | `preview` | always | off | | Loopback hosts: 127.0.0.0/8, ::1, 0.0.0.0, localhost. Also `termios diff`, a sheet of local text, one at a time. |
| `preview.remote` | `preview` | session | off | hosts: always, off | Every other host. |
| `install.link` | `install-ipa` | ask | off | | Every install needs Face ID, Touch ID, or the passcode; `always` does not exist. |
| `automation` | `automation` | off | session | | Each session needs authentication. |

Any settings change that allows more than before needs a confirmation in
Settings (on a consent prompt, the tap on "Always Allow") and then Face ID,
Touch ID, or the device passcode. Such changes are a level raised (back from
`off` included), an allow-list entry added or raised, a blocked entry removed,
safe mode turned off, and Test Requests turned on. Lowering or blocking needs
neither. The prompt offers "Allow All Programs for Now" only where the level is
`session`, the level at which a session grant is honoured; at `ask` it offers
"Allow Once" and, under the rules above, "Always Allow".

The defaults of these newer subcommands are provisional until each subcommand's
review settles them:

| Capability | Coarse name | Default | Other levels | Subcommands |
|---|---|---|---|---|
| `auth` | `auth` | ask | off | `termios auth` (every request asks, then Face ID) |
| `secret` | `secret` | ask | off | `termios secret` (every request asks; reads then need Face ID) |
| `photos` | `pick` | always | ask, session, off | `termios pick`; the system picker is the consent |
| `camera` | `camera` | always | ask, session, off | `termios camera`, `termios scan`; the user presses the shutter |
| `contacts` | `contacts` | always | ask, session, off | `termios contacts`; the system picker is the consent |
| `camera.capture` | `camera` | off | session, always | `termios camera --capture` (and `termux-camera-photo` with it on): a photo with no camera view and no shutter, while Termios is in front, with a banner naming the program. Also needs `camera`. Three at once, then one every 5 seconds |
| `contacts.list` | `contacts` | off | session, always | `termios contacts --all` (`termux-contact-list`): the name and first number of every contact, without a picker. Also needs `contacts`. Three at once, then one a minute |
| `admin` | `sudo` | ask | off | `sudo`: one command as `root`. The prompt, titled "Run as administrator", has only Deny and Confirm, and Confirm needs Face ID, Touch ID, or the passcode; neither `session` nor `always` exists (a stored `session` reads as `ask`). The prompt shows the whole command (one too long to show is refused) and the asking program's name, process id, parent, and terminal. In safe mode `sudo` refuses. Off sends `sudo` to the password (`doas`); only then does the `doas` rule exist, which the app writes and removes with the level. See [Users and administrator commands](manual/linux.md#users-and-administrator-commands) |
| `speech` | `listen` | ask | session, always, off | `termios listen` |
| `record` | `record` | ask | session, always, off | `termios record` (asked once its arguments are read; `--status` and `--stop` ask nothing), and the microphone for `termios listen` |
| `download` | `download` | session | ask, off; hosts: always, off | `termios download`, per host of the canonical URL |
| `vision` | `vision` | always | off | `termios ocr`, `termios barcode`, `termios convert-image` (images are decoded inside the app) |
| `torch` | `torch` | always | off | `termios torch` |
| `brightness` | `brightness` | always | off | `termios brightness` |
| `audio` | `audio` | always | off | `termios audio` |
| `sensor` | `sensor` | session | ask, always, off | `termios sensor` |
| `network` | `network` | always | off | `termios network` |
| `ssh.sign` | `ssh` | off | ask | the host bus `ssh-agent` service: listing keys, naming the server, and each signature ([host bus](HOST_BUS.md#ssh-key-agent)) |
| `ssh.key` | `ssh` | off | ask | `termios ssh-key create`, `policy`, `delete`, `forget-host` |
| `midi` | `midi` | ask | session, always, off | `termios midi list`, `monitor`, and `send`, for instruments connected to the phone; none of them asks when only the self-test's loopback is involved, and `list` does not ask when no instrument is connected |
| `bluetooth` | `bluetooth` | off | session, always | `termios ble`: scanning for Bluetooth LE devices, and connecting to, reading, writing, and following them. Nearby devices can reveal where the phone is |
| `jit` | `jit` | off | ask, session, always | `termios jit-exec`, which `termios jit` uses: JavaScript and WebAssembly the program supplies run in a hidden web view with no network ([JIT lane](JIT_LANE.md#security)) |

For the capabilities in this table, `always` on a capability whose default is
not `always` needs authentication, and the prompt offers "Allow All Programs for
Now" at the level `session`. Some of them have further rules:

- **`ssh.sign` and `ssh.key`** are off until the user turns them on, which needs
  authentication like every raise, and have no `session` or `always`: every
  signature and every key change shows the prompt, and `ssh.key` also needs
  device owner authentication. Safe mode turns both off.

  An approved `ssh.sign` prompt allows exactly what its "Allows" row says, once:
  "this program may log in as USER to the server holding this key" (named only
  when Termios has that host key pinned), or one signature over a document in a
  namespace the key's policy names. Nothing else is ever signed, and no approval
  carries over to the next signature. Approving a login to a server whose key
  was not approved before also trusts that key under the name the program gave,
  as the prompt says.
- **`bluetooth`** is off until the user turns it on, which needs authentication
  like every raise. Like `location`, it has no `ask`, a session grant never
  opens it while it is off, and safe mode turns it off. A running `termios ble`
  command ends with status 5 as soon as the permission no longer allows it. For
  a command allowed without asking (at `always`, or by a session grant), that is
  once the level or grant no longer holds; for one allowed once at the prompt,
  it is when the permission is turned off or safe mode is on.
- **`jit`** is off until the user turns it on, which needs authentication like
  every raise, and safe mode turns it off. A denied job runs the guest's own
  tool instead.
- **`camera.capture` and `contacts.list`** are off until the user turns them on,
  which needs authentication like every raise. Like `bluetooth`, they have no
  `ask`, a session grant never opens them while they are off, and safe mode
  turns them off. Their commands ask Termios's prompt first and iOS's camera or
  contacts access only after it, so a refusal (status 5) never shows an iOS
  dialog; a usage error is status 2 whatever the level. A running
  `termios camera --capture` stops, without a photo and with status 5, as soon
  as `camera.capture` no longer allows it, by the same rules as `termios ble`.
  The Settings page of `contacts.list` warns that at `always` every Linux
  program can read every contact's name and numbers without asking.

Requests the host bus makes for a guest program keep their cooldowns and prompt
limits per program, by executable ([host bus](HOST_BUS.md#services-in-the-app)).

The next table lists commands whose consent is a system picker, a sheet, or the
user's own choice, and newer actions:

| Capability | Coarse name | Default | Other levels | Uses |
|---|---|---|---|---|
| `files.pick` | `files` | always | off | `termios files` copying in |
| `files.mount` | `files` | always | off | `termios files --in-place` and `--git`, `termios mounts` |
| `files.export` | `export` | always | off | `termios export` |
| `quicklook` | `quicklook` | always | off | `termios quicklook` |
| `busy` | `busy` | always | off | `termios keepalive job begin` (`termios busy`) |
| `notify.ask` | `notify` | always | off | `termios notify --ask` |
| `web.local` | `web` | always | off | `termios web open` and `goto` to loopback hosts |
| `web.remote` | `web` | session | off; hosts: always, off | `termios web open` and `goto` to other hosts, per host, and every later action on the page |
| `web.persistent` | `web` | off | always | `termios web open --persistent` and `termios preview -p`: pages with the cookies, storage, and sign-ins kept between sessions ([below](#saved-sign-ins)) |
| `serve` | `serve` | always | off | `termios serve`; `-a` also needs `net.listen` ([Servers on the network](#servers-on-the-network)) |

Inbound requests, which come from outside the guest:

| Capability | Coarse name | Default | Other levels | Uses |
|---|---|---|---|---|
| `shortcuts.run` | `shortcuts.run` | off | always | The Run Command, Run Script File, and Open Terminal with Command actions in Shortcuts ([Shortcuts](SHORTCUTS.md)). Shown in settings as "Allow Shortcuts to run commands". |
| `shortcuts.locked` | `shortcuts.locked` | off | always | Run Command, Run Script File, and Queue Job while the phone is locked ([Shortcuts](SHORTCUTS.md#turning-it-on)). Shown in settings as "Allow Shortcuts to run commands while the phone is locked". |
| `shortcuts.jobs` | `shortcuts.jobs` | off | always | The Queue Job action in Shortcuts, which queues a job for `termios jobd` naming a template defined in the guest ([Job spool](JOB_SPOOL.md#queue-job-from-shortcuts)). Shown in settings as "Allow Shortcuts to queue jobs". |

A Shortcut or an automation can run while nobody watches the phone, so
`shortcuts.run` is off until the user turns it on, which needs
authentication like every other raise, and it never prompts. Safe mode
refuses it. `shortcuts.locked` works the same way and is asked only for a run
that arrives while the phone is locked, after `shortcuts.run`. For Queue Job
only, `shortcuts.jobs` works the same way as `shortcuts.run`; it does not allow
Run Command, and `shortcuts.run` does not allow Queue Job.

A command started from Shortcuts runs as an ordinary guest process of the user
the terminal logs in as, and every phone feature it asks for goes through this
broker like a command typed in the terminal. Since a prompt needs Termios in the
foreground, requests at `ask`, and at `session` without a grant, fail with
status 3 while Termios runs in the background.

`termios facts` uses `info`, and `termios clipboard get` and `set` use
`clipboard.read` and `clipboard.write`.

For the web, `termios web open` and `goto` check `web.local` or `web.remote` for
the host of the URL they load, and load exactly the canonical URL the prompt
showed. Every main-frame navigation of a session, including the ones a page
starts by itself, passes `decidePolicyForNavigationAction`, which never shows a
prompt. It lets the navigation through only to the host the last `open` or
`goto` was approved for or to a host already allowed (`always`, a session grant,
or a loopback host). All other `termios web` actions ask again for the host of
the page shown at that moment, like a navigation, also when it is the host
`open` or `goto` was approved for: "Allow Once" covers one command, and only
`always` or a session grant lets the actions that follow run without a
prompt.

### Saved sign-ins

`termios web open --persistent` and `termios preview -p` use the app's
persistent web data store, which keeps cookies and storage between sessions.
Whatever the owner signed in to in such a session is signed in again in later
ones, and scripts the program runs (`termios web eval`, `cookies`, `preview -e`)
act as that account. Both commands need `web.persistent`, a switch that is off
until the owner turns it on (with authentication, like every raise) and that
safe mode turns off. The switch never prompts by itself; while it is on, the
host prompt of such a session adds "Uses your saved sign-ins" in the app's own
text, and the reason shown for authentication says so too. Every action of a
persistent `termios web` session checks the switch again, so turning it off
stops the sessions already open.

### Device requests from pages

A page in `termios web` or `termios preview` can ask WebKit for the camera,
the microphone, or motion sensors itself. The app answers these requests
(`WKUIDelegate`) from the policy: denied unless `camera`, `record`, or
`sensor` is allowed now without a prompt, and never granted directly, so
WebKit's prompt naming the page's origin still asks. A headless session
denies them all. Refusals go in the activity log.

`navigator.geolocation` has no such decision in WebKit's public API. Unless
`location` is allowed now, a script that runs at document start removes
`navigator.geolocation` from the page's world in every frame, which is best
effort ([web.md](guest-commands/web.md#termios-web)).

`termios keepalive on`, `mode`, `set`, and `schedule` use `keepalive`, while
`off`, `status`, and the reports need nothing; `memory watch` signals a guest
process, which the guest could do itself. `termios listen` from the microphone
also needs `record`. Files received from other apps (share sheet, drag and drop,
Open In) need no prompt, since the user sends them, and are logged in the
activity list.

Files folders are mounted only after the user picks them in the system
document picker, which is the consent; guest programs cannot mount other host
folders (see [Host folders and preferences](#host-folders-and-preferences)).

### Hard-denied URL schemes

No setting opens these schemes by link: `shortcuts`, `workflow`,
`livecontainer`, `livecontainer2`, `livecontainer3`, `sidestore`, `altstore`,
`altstore-classic`, `itms-services`, `itms-beta`, `apple-magnifier`, `esign`,
`scarlet`, `feather`, `ksign`, `gbox`, `prefs`, `app-prefs`, `termios`,
`ictrl`, `file`, `javascript`, `data`, `blob`, `about`. The list lives in the
permission core (`guest_scheme_hard_denied`), and `termios open` asks the same
function. Shortcuts and installs go only through `termios shortcut` and
`termios install-ipa`, which have their own capabilities.

### URL canonicalisation

Before a URL reaches a prompt or the system, the broker rewrites it into one
unambiguous form and refuses what it cannot make unambiguous:

- user information (`https://good.example@evil.example/`) is refused;
- backslashes, spaces, and controls in the host are refused, and controls
  anywhere;
- host names are lowercased, percent-decoded, and converted to ASCII, with
  international names in punycode (`xn--…`); the prompt marks them as
  international domain names; labels are at most 63 characters, and labels
  with combining marks or variation selectors are refused;
- only `localhost` itself, 127.0.0.0/8, `::1`, and 0.0.0.0 count as this
  device; `name.localhost` is an ordinary host;
- bidirectional, zero-width, and other invisible characters in a host are
  refused; elsewhere in the URL they are percent-encoded;
- numeric IPv4 forms (`2130706433`, `0x7f.1`, `0177.0.0.1`, `127.1`) become
  dotted quads, as browsers read them;
- default ports are dropped, and bytes that RFC 3986 does not allow in a path,
  query, or fragment are percent-encoded;
- the result must parse with `NSURL` to the same scheme and host.

## Prompts

A prompt is shown when the level is `ask`, or `session` without a grant yet.

- **Own window.** The prompt is a custom view controller in its own
  `UIWindow` above the app's windows, at alert level plus 100. Guest sheets
  and alerts are presented from the main window, below it.
- **Native fields only.** It shows, from the top: the test mark for test
  requests, the capability, the target whole in large bold type (the host for
  links, wrapped, never cut), notes for international names, plain http, and
  authentication, the detail under the caption "Details, as the program gives
  them" in a tinted monospaced block (Dynamic Type), the description, and the
  requesting process as the program names itself. Guest text is escaped
  (controls, bidirectional, invisible, and unusual space characters appear as
  `\u{202E}`; runs of spaces show as one), and long text is cut in the middle.
- **Opaque.** The backdrop hides the terminal, so nothing a program prints can
  sit next to the card and read as part of it.
- **Buttons.** The prompt has Deny, Allow Once, and, where offered, Allow All
  Programs for Now and Always Allow (each with a note that it covers every
  program, and for "Allow All Programs for Now" how long it lasts).

  Each button has a fixed slot of fixed height at the bottom of the card, whose
  bottom edge is a fifth of the safe area's height above its bottom (at the
  bottom in windows less than 750 points high and at the larger text sizes),
  whatever the text; the text above grows upwards, then scrolls. From the
  bottom (from the left in compact height), the order is Deny, Allow Once
  (Confirm for `sudo`), Allow All Programs for Now, and Always Allow. A button
  not offered leaves its slot empty, so no text a program supplies can move
  an Allow button onto the place of Deny, and Always Allow is never where
  Deny or Allow Once is in another prompt.

  `sudo` gets its own layout: the title "Run as administrator", the rows of
  the command, and only Deny and Confirm. A tab that is not on screen and
  files the user can change are named above the command, in bold.

  Return and Escape mean Deny, from 600 ms after the prompt appears, so typing
  that was under way does not deny by accident; Return never means Allow.
- **Inert buttons.** No button accepts a tap in the first 600 ms after the
  prompt appears, and a touch that began before it appeared never counts. The
  Allow buttons (Confirm for `sudo`, Always Allow included) accept taps only
  after 600 ms in which the prompt was visible, the app active, the card
  unmoved, and no other touch began. Every touch that begins anywhere but on a
  live Allow button, any change of the card's frame or size class, a keyboard
  frame change, the prompt losing key status, and the app becoming active
  restart the 600 ms. Always Allow waits 1.5 s instead.
- **Back to back.** A prompt that appears within 3 s of the last one closing
  (denied, allowed, withdrawn by its program, or timed out) shows "A new
  request, right after the last one: read it again." and no button or key
  takes effect for its first 2 s. This covers a program that answers a Deny
  with a new request at once, and one that withdraws the request on screen
  and puts another in its place.
- **Foreground only.** No prompt is shown while Termios is not active in the
  foreground, and a prompt is withdrawn (status 3) when the app moves to the
  background. A prompt waits at most 60 seconds, not counting the time spent
  authenticating after Allow (up to 3 minutes in all). Ctrl-C on the requesting
  command withdraws its prompt, and so does a fatal signal (INT, TERM, HUP,
  QUIT, or KILL) to a program whose request came from opening a device node.
- **Above the terminal's own UI.** The window level is above the main
  window and everything presented in it, including the compose box, the find
  bar, and the key bar with its editor. The prompt's window becomes the key window
  and its controller the first responder, which takes the software keyboard
  and anything attached to it off the screen. The card is pinned to the safe
  area and does not follow the keyboard, so first-responder changes underneath
  cannot move it; if another window takes key status, the prompt takes it back
  (a few times) and restarts the inert period. Only the prompt's own
  buttons, a timeout, cancellation of the command, or the app leaving the
  foreground close it; when it closes, the previous key window becomes key
  again. Windows that other code adds above the main window must stay below
  alert level plus 100.
- **Inert guest sheets.** Sheets, alerts, pickers, and menus that a guest
  command raises (the share sheet, `termios dialog`, the camera, a shown
  `termios web` session) take no touch until 600 ms after they finished
  appearing, restarted by every touch that begins meanwhile, so a tap meant
  for the keyboard or the terminal cannot land on an item such as an AirDrop
  target. A clear window at alert level plus 50 takes those touches; it is
  never key, so the keyboard stays usable, and it goes away at once when the
  sheet closes. Sheets the user opens from Termios's own interface are not
  delayed.
- **One at a time.** Prompts are shown one after another. At most three
  prompts can open in a burst, then one per 10 seconds; a request beyond that
  waits for its turn up to 10 seconds, then gets status 7. Test requests take
  part in this limit. After the user denies a target, or does not answer, the
  same target is denied without a prompt for 30 seconds; a denied test request
  starts the same cooldown. `sudo` has no cooldown: each command asks.
- **Authentication.** Changes in settings that allow more, every install,
  every automation session, `auth`, and `secret` reads need device owner
  authentication (`LAPolicyDeviceOwnerAuthentication`), so none of them is
  possible on a device without a passcode. Face ID shows no text and needs no
  deliberate act, so a deliberate tap always comes first. In settings that tap
  is the switch or row, then Confirm in a confirmation alert. On this prompt it
  is Allow, Confirm, or Always Allow, which go straight to authentication: the
  inert period above, and the rule that a touch from before the prompt never
  counts, keep a tap meant for the terminal from reaching them. The reason
  names the capability and target (for `sudo`, the command) for Touch ID and
  the passcode screen.

Guest UI is shown one sheet or alert at a time (exit status 6 for a second
one, and while a consent prompt is open). A consent prompt does not take part
in that order: it may appear above a guest sheet that is open. In the other
direction, a guest sheet requested while a prompt is open goes to the main
window, below the prompt, because the window lookups for
guest UI (`app/GuestSupport.m`) and for the inbound-files notice skip the
prompt's and the indicator's windows (`guest_policy_owns_window()`). Sheets
that present outside the one-at-a-time order, such as the `termios web`
session sheet, still present from the main window, and closing them dismisses
only what that window presented, so they cannot cover or close the prompt.

Termios asks for permission only in this prompt, never in the terminal and
never in an alert titled by a Linux program.

## Storage

The policy is one Keychain generic-password item (service `guest-policy`,
account `policy`) holding JSON, with
`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`, in the app's own access
group (its `application-identifier` entitlement). The only thing kept outside
the item is one flag in `NSUserDefaults`, `GuestPolicySaved`, set once a
policy has been saved or read; guest programs cannot change it.

- No item and no flag (a new installation): the table defaults.
- No item although the flag is set: safe mode, since the lost item may have
  held stricter settings. Settings say that the saved policy is gone; saving
  any change there (turning safe mode off, for one) stores a new item. Termios
  looks for the item again at the same times as for an unreadable one.
- An item that exists but cannot be read or parsed: safe mode, since the
  item may have held stricter settings. It is read again at the next request
  after 30 seconds, and as soon as protected data becomes available (the
  first unlock after a restart), which also sets the device services switch.
- A change that cannot be saved applies until Termios quits, and settings say
  so.
- Re-signing Termios under another team changes its access group, and the
  Keychain item does not move with a restore to another device, so in both
  cases the item is missing although the flag is set: safe mode, as above.
- When the signed app has no usable access group (error -34018), the item is
  kept in the app's default group and settings warn about it: some signers
  make that group shared by every app of the team.
- Termios has to run as a standalone app. Inside LiveContainer it would share
  a keychain and a container with other apps.

Session grants, cooldowns, rate limits, and the activity log are kept in
memory and end when Termios quits.

## Safe mode

Safe mode is a switch in settings, stored in the Keychain item. While it is on,
every request except `info` and `haptic` is denied (`termios info`, `facts`,
`permissions`, `version`, and `help` keep working), and Files folders are not
mounted at launch. Safe mode also disables the keep-alive through its
coordinator (`keepalive_set_disabled`), at launch too: every location, audio,
and continued-processing hold is released, and location data for programs is
withdrawn. Leaving safe mode restores the user's keep-alive settings.

Turning safe mode on also forgets session grants, and turning it off needs
device owner authentication after a confirmation. `termios permissions open`
does not open the settings while safe mode is on; they open from Termios itself.
Safe mode is deliberately absent from the Settings app, whose values live in
`NSUserDefaults`.

## Activity

The broker records requests with time, capability, target, decision, and the
requesting process, in three lists of up to 200 entries each: the user's
answers to prompts (and files the user sent to Termios), refusals made without
asking, and routine allowed requests. A flood of one kind cannot push another
out: a program that sets off refusals in a loop, cheap with a capability set to
Off, does not hide the user's answers. Allowed `info` and `haptic` requests are
not recorded. The lists are in **Settings > Permissions > Activity**.

An allowed request shows nothing on the screen by itself. Only a warning, such
as one about an SSH server that presents another host key than the pinned one,
shows a short strip at the top of the screen, outside the terminal
(`guest_activity_flash()`). Tapping the strip opens the activity list.

## termios permissions

```sh
termios permissions            # print the policy as JSON (also: show)
termios permissions open       # open the settings; exits when they close
termios permissions test CAPABILITY [TARGET [DETAIL]]
```

`termios permissions` cannot change the policy.

`open` presents the native settings, which ignore taps for 600 ms on every
screen shown, so a program cannot time them under the user's finger. It follows
the guest UI rules (status 3 in the background, 6 while another sheet or a
prompt is open), and in safe mode it is refused with status 5.

`test` sends one request through the broker with the real decision and the real
prompt, marked as a test at the top of the card. The test grants nothing, takes
a prompt token, and starts a cooldown when denied like a real request. It works
only while Test Requests is on in settings (off at every launch; turning it on
needs authentication). The command prints
`{"capability", "target", "allowed", "prompted", "reason"}` and exits with the
request's status.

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
                 "title": "Open web links", "listed": 1},
    "open.scheme": {"level": "off", "setting": "off", "levels": ["off"], "title": "...", "listed": 0},
    "clipboard": "session",
    "info": {"level": "always", "setting": "always", "levels": ["off", "always"], "title": "..."}
  }
}
```

- `capabilities` maps a name to a level string or to an object with a
  `level` string. The level vocabulary is `off`, `ask`, `session`, and
  `always`.
- Every capability in the table appears under its own name with an object.
  `level` is what a request meets before its target is known: `off` in safe
  mode; for `open.scheme`, the most permissive listed scheme. `setting` is the
  stored level. `listed` counts the allow-list entries where the capability
  has a list; the entries themselves are shown only in settings, so a program
  cannot learn which Shortcut names or hosts run without asking.
- Coarse names (`open`, `clipboard`, `preview`, `install-ipa`, `pick`,
  `listen`, `files`, `export`) appear as level strings: the most restrictive
  level among their capabilities that are not `off`, or `off` when all of
  them are. A client that sees `off` can leave the
  feature out entirely.
- `storage` is `keychain`, `defaults`, `unreadable`, `unsaved`, or `missing`.
- New fields and names may be added within schema 1; a change of meaning
  raises `schema`.

## Host folders and preferences

**The rule.** The app never reads back, follows links in, or trusts anything
inside a directory the guest can write. What the guest can write, it can also
replace with a symbolic link, a FIFO, a device node, or malformed data, and the
filesystem does not enforce read-only mounts. Data the app needs again goes
where the guest cannot reach it: the Keychain for the permission policy,
memory for session grants and the activity log, and app directories that are
never mounted.

**Guest mounts.** The app sets `realfs_guest_mount_policy` at startup to
refuse every `mount -t real` from a guest program with `EPERM`, logged in the
activity list. The refusal includes the app's Documents folder, which reaches
the guest only as the shared folder at `/mnt/Termios`. The check runs on the
directory actually opened, after symbolic links and `..` are resolved. Other
folders reach the guest
only through the Files picker (the Mounts screen, `termios files --in-place`),
where the user chooses them. The command-line build sets no policy and mounts
any directory as before.

**App mounts.** Mounts the app makes itself do not pass the guest policy.
Each one is listed here and in `tests/policy/command-coverage.c`, which fails
when code in `app/` mounts anything else:

| Mount | Guest path | What the app reads back |
|---|---|---|
| The root filesystem (`roots/NAME/data`) | `/` | Files the app installs and later reads: command placeholders and scripts in `/usr/local/bin`, `/etc/resolv.conf`; these readers must refuse links, FIFOs, and devices. The metadata database sits outside the mounted directory. |
| `/proc`, `/dev/pts` | | Nothing; virtual filesystems. |
| Folders picked in Files | where the user chose | Nothing. |
| The shared folder (`Documents`) | `/mnt/Termios` | Nothing. Themes moved to Application Support for this reason. Open in copies that iOS puts in `Documents/Inbox` are read once, without following links, and removed. Nothing for the self-test: its script and results are in `Library/SelfTest`, outside the guest ([SELFTEST.md](SELFTEST.md#in-the-ios-simulator)). |

`/run/termios` is not a mount: its files are device nodes that give the guest
read-only copies, and the app never reads back anything the guest writes there
([Background work](BACKGROUND.md)).

**Preferences.** `/proc/ish/defaults` and `/proc/ish/.defaults` stay readable,
but a guest program can write or remove only the appearance keys
`font_family` (up to 512 characters), `font_size` (6 to 72), `theme` (an
installed theme's name), `accent` (one of the five accent names),
`color_scheme`, `cursor_style`, and `blink_cursor`, and `key_bar`, the key bar
layout, which the app validates when it loads it. The boot and launch commands,
the hostname, the status bar setting, mount bookmarks, the default root, and
every other key are read-only for the guest (`EACCES`).

Other ways a guest program names host paths:

| Route | State |
|---|---|
| `/proc/ish/documents` | Prints the Documents path; information only, since guest programs cannot mount it themselves. |
| `/proc/mounts`, `/proc/self/fd` links | Can show host paths of mounts; information only. |
| Mount options | No filesystem reads a host path from them. |
| Bind mounts (`MS_BIND`) | The source is a guest path, and the mount shows what the guest has there. Host folders are mounted by the app only, from the document picker. |
| Guest command arguments | Built-in commands receive guest paths and open them through the guest filesystem. |
| Native program arguments | A bundled native program that opens files through the guest filesystem (`NATIVE_HANDLER_GUEST_ARGS`) gets its arguments as typed. Any other gets host paths from `exec_handler` (`kernel/native_offload.c`): every argument that is a guest path, also after `--name=` or in a `file:` URL, is resolved by the guest walk, which follows guest links and `..` (so `/../../Library` is the guest's `/Library`), and then by a host walk that follows no host link and must stay inside the guest's root or a mounted folder. A path on a mount that the guest made read-only refuses the run (`EROFS`). A path that does not resolve there, a `file://` URL naming another host, or text that names a place outright, refuses the run (`EACCES`); a single word that names nothing stays text. |
| `ioctl` | No realfs ioctl takes a path. |
| Unix sockets | Bound to app-chosen names under `tmp`, never to guest-supplied host paths. |

## The phone's device services

By default, guest sockets do not reach the phone's own device services, such as
`lockdownd` on TCP port 62078. With a loopback VPN on (SideStore's StosVPN or LocalDevVPN,
as used by sideloading and debugging tools), those services become reachable
from any app at the VPN's target address (10.7.0.1 by default, in 10.7.0.0/24).
From a guest socket, `connect` to them fails with `ECONNREFUSED`, as a rejecting
firewall rule answers on Linux, and `sendto` or `sendmsg` with an address fails
with `EPERM`, as for a datagram a local firewall rule drops. `fs/net_policy.h`
refuses these destinations:

| Destination | Refused |
|---|---|
| any address in 10.7.0.0/24 | while one of the phone's interfaces has an address in it (the VPN is on) |
| port 62078 | on loopback (127.0.0.0/8, `::1`), the unspecified address, any link-local address (fe80::/10, 169.254.0.0/16), or any address of the phone's interfaces |

IPv4-mapped IPv6 forms (`::ffff:10.7.0.1`) count as their IPv4 address. A
socket connected while the VPN was off is checked again on each `write`,
`send`, or `sendmsg` without an address. If the phone's interface addresses
cannot be read, the destination is refused. Other loopback and local network
traffic is not affected. Each refusal is logged as `NETPOLICY`. Native programs
open their own sockets and are not covered.

The switch for this rule is a C function,
`sock_set_device_services_allowed(bool)` in `fs/sock.h`, off by default. The app
sets it from the capability `net.device-services`, shown in settings as "Allow
connections to the phone's device services". That capability is `off` by
default, otherwise `always`, never a prompt; turning it on needs authentication
like any other raise, and safe mode turns it off. The app applies it at launch
and whenever the policy changes, so it holds from the next `connect`, `sendto`,
or `sendmsg`. The setting names the risk: while a development VPN is on, a guest
program could talk to the phone's developer services, and with the phone's
pairing file do what a development tool can.

Sources for the addresses and the port: the defaults of SideStore's StosVPN
(`StosVPN/ContentView.swift`: device 10.7.0.0, target 10.7.0.1, mask
255.255.255.0), StikDebug's target address
(`StikDebug/Device/DeviceConnectionContext.swift`), and the lockdown port in
the `idevice` library that StikDebug uses (`idevice/src/services/lockdown.rs`).

## Servers on the network

Guest sockets are the app's own sockets, so a guest server that listens on
every address is reachable from the Wi-Fi network, a VPN such as Tailscale,
and any other network the phone is on. The capability `net.listen`, shown in
settings as "Allow servers on the local network", decides whether it may.
This capability is `off` by default, otherwise `always`, never a prompt; turning
it on needs authentication like any other raise, and safe mode turns it off.

The app sets the kernel's switch, `sock_set_net_listen_allowed(bool)` in
`fs/sock.h`, at launch and whenever the policy changes; the switch applies from
the next `bind`, `listen`, or group join. A guest server already listening on the
network when the permission goes off keeps listening until it is restarted,
as the setting's footnote says. `termios serve -a`, whose socket is the app's
own, checks the permission while it serves and stops within 0.2 seconds of
it going off, with status 5.

While `net.listen` is off, these rules hold for TCP and UDP sockets
(`fs/net_policy.h`, `net_policy_listen`):

| Bind or listen | What happens |
|---|---|
| loopback: 127.0.0.0/8, `::1`, `::ffff:127.x.x.x` | As asked. |
| 0.0.0.0, `::ffff:0.0.0.0` | Bound to 127.0.0.1 (`::ffff:127.0.0.1`) instead. |
| `::` with `IPV6_V6ONLY` set | Bound to `::1` instead. |
| `::` dual-stack (the default) | Bound to `::ffff:127.0.0.1`: one host socket has one address, so it answers on 127.0.0.1 and not on `[::1]`. Where the host refuses that bind, `::1`. |
| `listen` without a `bind` (TCP) | Bound to loopback first, as above. |
| a UDP socket bound to the wildcard address and port 0 | As asked: every UDP client gets that address at its first send, so the explicit form (a resolver's) is no server. |
| any other address: one of the phone's, link-local, multicast, another host's | `EACCES`, whatever the port. |
| joining a multicast group | `EACCES` (with the permission on, `EINVAL`: joins are not passed to the host). |

`getsockname` reports the address bound. A TCP socket whose wildcard bind
was narrowed and that then connects to another host gets a new host socket
bound to the wildcard address and the same port, with the options it had,
so outgoing connections work as before. A UDP socket bound to a fixed port
on the wildcard address is taken for a server: it stays on loopback and
cannot send to other hosts until the permission is on. Unix sockets, loopback,
and connections the guest makes are not affected.

Each refusal is logged as `NETPOLICY` in `dmesg` and as one line in the activity
list; a narrowed bind is logged in `dmesg` only. The command-line runtime has no
policy and lets
programs listen as before; `ISH_NET_LISTEN=0` in its environment gives it
the app's default, which `tests/arm64/net/net-listen.c` uses.

Commands that listen on the network for the guest check the permission
themselves, refuse with one line naming it and the way to turn it on, and
cannot be told to skip it: `termios serve -a`, whose socket is the app's own,
and `termios sshd setup --listen wifi|vpn|all|ADDRESS` and `start`
([Inbound access](INBOUND_ACCESS.md#security)). mosh's UDP ports need it too.

## Impossible regardless of settings

- A guest program changing the policy, safe mode, or session grants.
  `termios permissions` only prints, opens the native settings, and runs test
  requests that grant nothing.
- Opening a hard-denied scheme by link.
- A grant from anything but a tap on the native prompt or settings, or
  device owner authentication where required. The one exception is the
  simulator self-test launch (`--termios-self-test`, a launch argument only
  development tools pass, compiled only into simulator builds and device
  builds that define `TERMIOS_DEVICE_SELF_TEST`), which holds session grants
  for `clipboard.read`, `sensor`, and `download` from `127.0.0.1` until its
  script finishes, each logged in the activity list
  ([SELFTEST.md](SELFTEST.md#in-the-ios-simulator)).
- A prompt or grant while Termios is not active in the foreground.
- An install without native confirmation and authentication.
- A `termios://` link starting an action or granting anything.

## Residual risks

- The guest is interpreted by Termios in the same process. A bug in the
  interpreter or the emulated kernel defeats every native check.
- Any guest program can read credentials stored in the guest and send them
  over the network; the policy covers phone features, not the network.
- Guest servers are reachable from other apps on the phone through
  loopback, and from the network once `net.listen` is on. Native programs
  open their own sockets and are not covered by `net.listen`.
- Text from previews, Shortcuts, and the clipboard can carry instructions for
  agent programs. An allowed Shortcut does whatever it was built to do.
- Prompts show what the program asks for; they cannot show why. A prompt
  that names the right host can still serve a phishing flow, such as a
  device-code sign-in started by someone else.
- Process names in prompts and the log are chosen by the programs.
- On realfs mounts (`/run/termios`, folders restored from older `ios` mounts) the
  host never follows a symbolic link: every path is opened one directory at a
  time with `O_NOFOLLOW`, so a link swapped in after the guest resolved the
  path fails with `ELOOP` (tested in
  `tests/arm64/upstream/guest-policy-fs.c`). Fakefs paths, Files folders
  mounted through bind mounts (`termios files --in-place`) included, are
  opened the same way; `rename` and `link` across a mounted folder's edge
  fail with `EXDEV` (tested in `tests/arm64/fs/bind-links.c`). The read-only
  switch is tied to the guest path of the mount.
- `termios jit-exec` runs code the program supplies in WebKit's WebContent
  process, with JIT. A WebKit bug that escapes the page's policy or the
  WebContent sandbox is outside these checks.
- A page in `termios web` can navigate by itself (links, redirects, scripts);
  the navigation goes through only to hosts already allowed. `termios
  download` keeps a redirected file only when the final host is the
  approved one or allowed without a prompt, but a background transfer that
  ran while Termios was suspended has already fetched it from that host.
- Another app can register the `termios` scheme and receive Shortcut results.
- The location arrow is the only system signal for keep-alive.
