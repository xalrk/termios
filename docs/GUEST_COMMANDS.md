# Guest commands

TermiOS provides commands that let programs in the Linux guest reach iOS
services. They are subcommands of one command, `termios`:

```sh
termios help                  # list the subcommands
termios version               # print the TermiOS version and build (also termios-version)
termios info | jq .battery_level
termios open https://example.com
termios notify -t build "finished"
termios web open --headless http://127.0.0.1:8000/ && termios web text h1
termios SUBCOMMAND -h         # options of a subcommand
```

An unknown subcommand prints the list and exits 2. Each subcommand is also
available as a hyphenated command, `termios-info`, `termios-open`,
`termios-notify` and so on, and `xdg-open` reaches `termios open`; these take
the same options and give the same exit statuses, but the subcommand form is
the preferred one. No package in the Alpine repositories installs an
executable named `termios`; the name otherwise belongs to the C header
`<termios.h>` and its manual page, termios(3), which `man termios` still
shows.

The commands are registered at startup as in-process
[native offload](NATIVE_OFFLOAD.md) handlers in the `iSH-ARM64` reference apps.
For each command the app creates a placeholder file in `/usr/local/bin` when no
file exists there, so the shell finds it through `PATH`; an existing file is
never changed, except that `/usr/local/bin/termios` itself is a small script
the app keeps up to date as long as it carries the `TermiOS-managed` marker
(it starts the self-test, which runs as a guest script). Only running exactly `/usr/local/bin/NAME` reaches the app's
command, so a program of the same name elsewhere in the guest is unaffected,
and `NO_OFFLOAD=1` in the environment turns the commands off. The placeholder
only runs if the app could not handle the command, and then exits with status
127. Output is passed to the guest byte for byte.

The commands run on the calling guest task. They receive their arguments
exactly as typed: text that begins with `/` stays text, and a file name is a
guest path, absolute or relative to the current directory. Ctrl-C, `SIGTERM`,
`SIGHUP`, `SIGQUIT` and `SIGKILL` cancel a waiting command within about 0.1
seconds: it closes any sheet or alert it showed and exits with 128 plus the
signal number. Commands that take file names read and write
those files only through the guest filesystem, including folders mounted from
the Files app, so symbolic links and ownership behave as they do for Linux
programs, error messages name the guest path, and a file a command creates,
such as the `termios preview -s` snapshot, is visible to the guest at once in
any directory.

Every command prints its usage on stdout and exits 0 when given `-h`. Commands
that report data print one JSON object on stdout. Exit statuses shared by the
commands:

| Status | Meaning |
|---|---|
| 0 | Success. |
| 1 | The user cancelled or declined, or the system refused the request. |
| 2 | Usage error or invalid argument. |
| 3 | The command needs TermiOS in the foreground and it is not. |
| 4 | Timed out. |
| 5 | Reserved for a request denied by policy. |
| 6 | Another command is showing a sheet or alert. |

Commands that show a sheet or alert do so one at a time; a second one exits 6
at once. If TermiOS is briefly inactive, for example under a system permission
prompt or Control Center, or another sheet is still animating away, a command
waits up to three seconds before giving up with status 3. Sheets and alerts
have a default limit of 600 seconds, changed with `-T SECONDS`; when it
passes, the command closes its sheet and exits 4. Options may come before or
after the other arguments, and `--` ends the options.

## termios info

```sh
termios info
```

Prints device and app facts as one JSON object:

| Key | Value |
|---|---|
| `model` | Model identifier, such as `iPhone15,2`. |
| `system_name`, `system_version` | Operating system name and version. |
| `app_version`, `app_build` | TermiOS version and build number. |
| `physical_memory` | Device memory in bytes. |
| `available_memory` | Memory the app can still allocate before iOS terminates it, in bytes. |
| `processor_count`, `active_processor_count` | Processor cores. |
| `thermal_state` | `nominal`, `fair`, `serious` or `critical`. |
| `low_power_mode` | Whether Low Power Mode is on. |
| `battery_level` | 0.0 to 1.0, or `null` when unknown. |
| `battery_state` | `unplugged`, `charging`, `full` or `unknown`. |
| `disk_free`, `disk_total` | Bytes free and total on the app's volume. |
| `disk_available_for_important_usage` | Bytes iOS would make available for important data. |
| `keepalive` | Whether `termios keepalive` is on. |
| `commands` | The interface version of each subcommand, such as `{"open": 2, "preview": 2, ...}`. A version rises when options, output or exit statuses change in a way a caller may need to detect. |

## termios open, xdg-open

```sh
termios open [-a] URL
xdg-open [-a] URL
```

Opens an `http` or `https` URL in the system browser. Programs that open a
sign-in page through `xdg-open` reach the same handler. With `-a`, a URL with
another app's scheme, such as `mailto:`, is opened as well, in the app
registered for it. Some schemes are always refused, with or without `-a`,
because they run actions or install software, or reach settings or TermiOS
itself: `shortcuts`, `workflow`, `livecontainer`, `livecontainer2`,
`livecontainer3`, `sidestore`, `altstore`, `itms-services`, `prefs`,
`app-prefs`, `termios`, `file`, `javascript`, `data`, `blob` and `about`.
Shortcuts and installers are reached only through `termios shortcut` and
`termios install-ipa`. Refused schemes, other schemes without `-a`, file paths
and malformed URLs exit with status 2. Links tapped in the terminal follow the
same rules as `termios open` without `-a`. The command returns 0 when the system opens the URL, 1 when it
declines (for example when no app handles the scheme), and 0 with a message
when the system gives no answer within 10 seconds.

## termios notify

```sh
termios notify [-t TITLE] MESSAGE...
```

Posts a local notification with the words of `MESSAGE` as its body and
`TITLE` as its title (default `TermiOS`). The fixed subtitle "From a Linux
program" marks its origin. The first use asks for permission to
show notifications. Notifications appear while TermiOS is in the foreground as
well. The command returns 0 once the notification is scheduled, 1 when
notifications are not allowed or the system reports an error, and 2 for a
usage error.

```sh
make && termios notify -t build "finished with status $?"
```

## termios keepalive

```sh
termios keepalive on
termios keepalive off
termios keepalive status
```

iOS suspends an app shortly after it leaves the foreground, which stops every
guest process. `termios keepalive on` keeps TermiOS running in the background
by keeping location updates active, the only background mode the app declares.
It asks for location permission if none has been given. While it is on, iOS
shows the location indicator in the status bar, and the battery drains faster.
`termios keepalive off` releases it. Each action prints the state:

```text
keep-alive: on
location permission: always
background activity session: held
latest location update: 3 s ago
```

On iOS 17 and later the app also holds a `CLBackgroundActivitySession` while
location updates are active, which Apple documents as the way an app keeps
receiving location updates in the background. Without it, updates have been
reported to stop about a minute after the app moves to the background on
recent iOS versions. The keep-alive ends when the app quits or iOS terminates
it, and is not restored at the next launch.

Holding `/dev/location` open has the same effect, for as long as the reading
process runs:

```sh
cat /dev/location > /dev/null &
```

## termios share

```sh
termios share [-t TITLE] [-T SECONDS] [FILE...]
some-command | termios share
```

Presents the system share sheet for the named files, or for the text read from
stdin when no file is given. `TITLE` becomes the subject where the receiving
app uses one, such as Mail. Each file is copied through the guest filesystem to
a temporary file that is removed when the sheet closes. Text from stdin is
limited to 16 MiB, and the terminal itself cannot be read as stdin, so text has
to come from a pipe or a redirection.

The command returns 0 when the user completed a share action and 1 when the
sheet was cancelled. A missing or unreadable file is a usage error (2), and 3
means TermiOS was not in the foreground.

## termios open-in

```sh
termios open-in [-T SECONDS] FILE
```

Presents the system menu of apps that can open the file, and hands a copy of
it to the app the user picks. The command returns 0 once the file is being
sent to an app, 1 when the menu was dismissed, no installed app can open the
file, or the user chose an action that is not an app (such as saving to
Files), 2 for a missing file and 3 when TermiOS was not in the foreground. The
temporary copy is kept for a minute after the menu closes so the receiving app
can read it.

## termios dialog

```sh
termios dialog confirm [-T SECONDS] MESSAGE...
termios dialog input [-T SECONDS] [-d DEFAULT] MESSAGE...
termios dialog choose [-T SECONDS] MESSAGE OPTION...
```

Shows a native alert and waits for the answer. The alert's title is always
"A Linux program asks"; the message appears in its body, shortened to 500
characters and without control or bidirectional formatting characters, and
choices are shortened to 100 characters. Return does not answer Yes. TermiOS
itself never asks for permissions in an alert with that title.

| Form | Result |
|---|---|
| `confirm` | Exit 0 for Yes, 1 for No. |
| `input` | Prints the entered text and exits 0; exits 1 on Cancel. `-d` fills in a default. |
| `choose` | Prints the chosen option and exits 0; exits 1 on Cancel. |

The command exits 3 when TermiOS is not in the foreground. It dismisses the
alert and exits 4 when no answer arrives within `-T SECONDS` (default 600).

```sh
if termios dialog confirm "Delete build output?"; then rm -rf build; fi
name=$(termios dialog input -d world "Name to greet") && echo "hello $name"
```

## termios say

```sh
termios say [-n] [-r RATE] [-l LANGUAGE] [TEXT...]
```

Speaks the text, or the text read from stdin when no `TEXT` is given, with the
system voice. `RATE` runs from 0.0 (slowest) to 1.0 (fastest), default 0.5.
`LANGUAGE` is a code such as `en-US` or `fr-FR`; an unknown code is a usage
error, and so is empty text. Speech plays even with the silent switch on, and
lowers other audio while it lasts. Text from several commands is queued and
spoken in turn. The command waits until its speech ends and exits 0, or 1 when
the speech was interrupted or audio could not start; `-n` returns at once.
Speech needs TermiOS in the foreground: the command exits 3 otherwise, and
speech stops when TermiOS moves to the background.

## termios haptic

```sh
termios haptic [light|medium|heavy|success|warning|error]
```

Plays an impact (`light`, `medium`, `heavy`; default `medium`) or notification
(`success`, `warning`, `error`) haptic pattern. Haptics play only while
TermiOS is in the foreground; otherwise the command exits 3.

## termios shortcut

```sh
termios shortcut [-i TEXT | -f FILE | -p] [-w SECONDS] NAME
```

Runs the shortcut called `NAME` in the Shortcuts app with the documented
`shortcuts://x-callback-url/run-shortcut` URL, passing `TEXT`, or the contents
of `FILE`, as text input. Input travels inside the URL and is limited to
64 KiB; for more, write it to the clipboard and pass `-p`, which gives the
shortcut the clipboard as its input:

```sh
cat report.txt > /dev/clipboard && termios shortcut -p "Save Report"
```

 Shortcuts switches to the foreground
while it runs and returns to TermiOS through the app's `termios://` URL scheme
when it finishes. The command then prints the shortcut's text output, which
Shortcuts returns as the `result` parameter of its success callback.

| Status | Meaning |
|---|---|
| 0 | The shortcut finished; its text output, if any, is printed. |
| 1 | The user cancelled the shortcut. |
| 2 | The shortcut reported an error (printed on stderr), Shortcuts could not be opened, or a usage error. |
| 3 | TermiOS was not in the foreground. |
| 4 | No callback within `SECONDS` (default 120). |

Only text output comes back. It is limited to 1 MiB, and when the guest's
stdout is a terminal, control characters other than newline and tab are
removed, since the output can come from anywhere the shortcut fetched it.
Callbacks with an outcome other than success, cancel or error are ignored. A shortcut that should return a result has to end
with an action that outputs text, such as Stop and Output. While Shortcuts is
in front, TermiOS keeps running only if `termios keepalive` is on; otherwise
the waiting command resumes when TermiOS returns.

## termios preview

```sh
termios preview [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k] [-p] URL
```

Shows an `http` or `https` page in a sheet with a web view, a Close button,
the fixed title "Web preview" and the page's host on its own line, marked "Not
secure" for plain HTTP and shortened at the start so the end of the name stays
visible. It lets a program running in the guest see what a page it serves looks
like, for example `termios preview http://127.0.0.1:8000/`. The app allows
plain HTTP to local addresses (`NSAllowsLocalNetworking`); whether iOS also
allows plain HTTP to public IP addresses under that key has not been checked
on a device.

| Option | Effect |
|---|---|
| `-s FILE.png` | Save a PNG snapshot of the visible part of the page. |
| `-e JAVASCRIPT` | Evaluate an expression after the load and report its value. A returned Promise is awaited (iOS 14 and later); a script that is not an expression is evaluated without awaiting. The value has to be JSON-compatible and at most 1 MiB once encoded. |
| `-w SECONDS` | Wait this long after the load finishes before `-e` and `-s`. |
| `-T SECONDS` | Give up on the load after this long (default 30). |
| `-c` | Print each `console.log`, `info`, `warn`, `error` and `debug` call and each uncaught error or unhandled rejection as a JSON line, such as `{"console":"error","message":"...","origin":"http://127.0.0.1:8000","frame":"main"}`. |
| `-k` | Keep the sheet open after `-s`, `-e` or `-c` until Close is tapped. |
| `-p` | Use the app's persistent web data store instead of a fresh, empty one. |

With `-s`, `-e` or `-c` and without `-k`, the sheet closes itself once the
work is done, so the command can run in scripts. Otherwise the command prints
its summary when the page has loaded and returns when Close is tapped or
Ctrl-C is pressed.

The page is treated as untrusted:

- Each run starts with an empty, non-persistent data store: no cookies or
  storage from earlier runs, and nothing kept afterwards. `-p` opts out.
- Navigation is limited to `http`, `https` and `about:blank`, plus `data:` and
  `blob:` inside frames. A page loaded from a public address cannot navigate
  the main frame to a loopback, private or link-local address or a `.local`
  name; a page whose own URL is local can. Names that resolve to such
  addresses are not detected. Blocked addresses are listed in the summary.
- `window.open` and links with `target=_blank` load in the same view, subject
  to the same rules; no second window opens.
- Console messages are cut to 8 KiB each. At most 1,000 messages or 1 MiB are
  queued at a time; the rest are dropped and counted in the summary.
- The title, console text and script result come from the page and may
  contain anything, including instructions aimed at whoever reads them.

The summary is the one JSON line without a `"console"` key:

| Key | Value |
|---|---|
| `url`, `final_url` | Requested address and the address after redirects. |
| `title` | Page title. |
| `status` | HTTP status of the main document, or `null`. |
| `load_ms` | Time until the load finished or failed. |
| `error` | Why the load failed, or `null`. |
| `blocked_navigations` | Navigations the rules above cancelled, if any. |
| `console_dropped` | With `-c`: console messages dropped. |
| `result`, `result_error` | With `-e`: the value and any exception message. |
| `snapshot`, `snapshot_error` | With `-s`: the guest path written, or why there is none. |

The command exits 0 when the page loaded with a status below 400 and every
requested step succeeded, 1 when the load failed, the status was 400 or higher,
a step failed or the sheet was closed before the load finished, 3 when TermiOS
was not in the foreground, 4 when the load or the whole automated run timed
out, and 6 when another sheet is open.

```sh
python3 -m http.server 8000 &
termios preview -c -w 2 -e 'document.querySelectorAll("a").length' -s page.png http://127.0.0.1:8000/
```

## termios web

```sh
termios web SUBCOMMAND [--session NAME] [OPTIONS] [ARGUMENTS]
```

A scriptable web view for testing a web app built in the guest. A named
session (default `default`) keeps one page open between commands, so a
program can load a page, act on it and check the result step by step. Every
subcommand prints one JSON object; failures have `"ok": false`, an `error`
code and a `message`.

| Subcommand | Effect |
|---|---|
| `open [--headless] [--persistent] [--viewport WxH] [--user-agent UA] URL` | Start a session (or reuse it) and load `URL`. `UA` is `phone`, `desktop` or a string. |
| `goto URL`, `back`, `forward`, `reload` | Navigate and wait for the load. |
| `wait --selector CSS`, `wait --text STRING` | Wait until a visible element matches. |
| `wait --idle` | Wait until the page has loaded and no fetch or XMLHttpRequest has been active for 0.5 s. |
| `wait --ms N` | Sleep (up to 60,000 ms). |
| `click TARGET`, `click --text STRING`, `click --at X,Y` | Scroll the element into view and click it. |
| `type TARGET TEXT [--submit]` | Type into a field one character at a time; `--submit` submits its form. |
| `fill TARGET VALUE` | Set a field's value at once and send `input` and `change` events. |
| `select TARGET VALUE...` | Choose options of a `<select>` by value or label. |
| `scroll [TARGET] [--by DX,DY]` | Scroll an element into view, or the page by an offset (one screen down by default). |
| `press KEY` | Send a key to the focused element: `Enter`, `Tab`, `Escape`, `Backspace`, an arrow key or one character. |
| `eval SCRIPT` | Evaluate an expression in the page and print its value; a Promise is awaited. |
| `text [TARGET]`, `html [TARGET]` | The visible text or the HTML of an element or the page (up to 4 MiB). |
| `query TARGET [--limit N]` | Matching elements with tag, text, attributes, box, visibility and a reference. |
| `snapshot FILE.png [--full-page] [--selector CSS]` | Save a PNG of the view, the whole page (up to 16,384 points high) or one element. |
| `console [--since N]`, `network [--since N]` | Logged console messages or requests after sequence number `N`. |
| `viewport WxH [--scale S] [--user-agent UA]` | Resize the view and zoom the page. |
| `cookies [--clear]`, `storage [--clear]` | Show or clear the session's cookies, or the page's local and session storage. |
| `show`, `hide` | Move the session into a sheet, or behind the terminal. |
| `close [--all]`, `sessions` | End sessions, or list them. |

`TARGET` is a CSS selector, or `@N` for an element reference printed by
`query`, `click` and the other element commands. References stay valid until
the page navigates. Element commands fail with `no-such-element`,
`not-visible`, `bad-selector` or `timeout`; navigation fails with
`navigation-failed` or, for a status of 400 or more, `http-error`. Waits
default to 10 seconds and loads to 30, changed with `-T SECONDS`.

Behaviour and limits:

- A session is shown in a sheet with Close and Hide buttons, or, with
  `--headless`, kept in a window behind the terminal, where it still renders.
  Either way the page runs only while TermiOS is in the foreground: iOS
  suspends web content in the background. At most four sessions exist at once.
- Each session has its own empty, non-persistent data store unless opened with
  `--persistent`, and the navigation rules of `termios preview` apply: a
  session whose first URL is public cannot navigate to loopback or private
  addresses.
- Clicks, typing and key presses are synthetic events. Pages see them as
  untrusted, so features that need a real user gesture (pop-ups, full screen,
  clipboard access, autoplay with sound) may not react.
- `alert`, `confirm` and `prompt` are answered automatically (dismissed, true,
  default text) and logged as console entries.
- The driver's helpers run in an isolated script world that page scripts
  cannot see. Console and network logs come from wrappers in the page's own
  world around `console`, `fetch` and `XMLHttpRequest`, plus resource timing
  and the main document's response; they are best-effort, and a page can add
  entries of its own. Each log keeps the newest 1,000 entries and counts what
  it dropped.

Exit statuses: 0 success, 1 a page-level failure (as reported in `error`), 2
usage, 3 TermiOS not in the foreground, 4 timeout.

A worked example, testing a small form served from the guest:

```sh
mkdir -p /tmp/site
printf '%s\n' '<form id="f"><input name="name"> <button>Greet</button></form><p id="out"></p>' \
  '<script>f.onsubmit = e => { e.preventDefault(); out.textContent = "Hello, " + f.name.value; };</script>' \
  > /tmp/site/index.html
(cd /tmp/site && python3 -m http.server 8000) &
termios web open --headless http://127.0.0.1:8000/
termios web fill 'input[name=name]' Ada
termios web click --text Greet
termios web wait --text 'Hello, Ada'
termios web text '#out' | jq -e '.text == "Hello, Ada"'
termios web snapshot greeting.png
termios web console
termios web close
```

## termios pick

```sh
termios pick [-v | -a] [-n COUNT] [-T SECONDS] DIRECTORY
```

Shows the system photo picker and copies the photos (videos with `-v`, either
with `-a`) the user picks, up to `COUNT` (default 1, at most 50), into
`DIRECTORY` in the guest, without overwriting existing files. The picker runs
outside TermiOS and gives the app only what the user picks, so no photo
library permission is involved. Prints `{"files": [...]}` with the guest
paths; exits 1 when the picker is cancelled.

## termios camera

```sh
termios camera [-c] [-T SECONDS] [FILE.jpg | FILE.png]
```

Takes a photo with the camera and saves it to `FILE` as JPEG, or PNG when the
name ends in `.png`. With `-c` it also reads barcodes and QR codes in the
photo and reports them; a file is then optional. The first use asks for camera
access. Prints the file, its size, the image dimensions and, with `-c`, the
`codes` found.

## termios contacts

```sh
termios contacts [-m] [-T SECONDS]
```

Shows the system contact picker and prints the contact the user picks (several
with `-m`) as JSON: names, organisation, phone numbers and email addresses. The
picker runs outside TermiOS, so no contacts permission is involved and only
the chosen contacts are returned.

## termios scan

```sh
termios scan [-T SECONDS] FILE.pdf
```

Opens the system document scanner, which finds page edges and corrects
perspective, and saves the scanned pages as a PDF.

## termios ocr, termios barcode

```sh
termios ocr [-f] [-l LANGUAGE] IMAGE
termios barcode IMAGE
```

Recognise text, or barcodes and QR codes, in an image file from the guest,
on the device. `ocr` prints the whole text and each line with its confidence
and bounding box; `-f` trades accuracy for speed and `-l` names a recognition
language such as `en-US`. `barcode` prints each code's symbology and content.
Boxes are fractions of the image, measured from the top left. This lets a
program read a screenshot, for example one saved by `termios web snapshot`.

## termios record, termios listen, termios voices

```sh
termios record [-d SECONDS] FILE.m4a | FILE.wav
termios listen [-d SECONDS] [-l LANGUAGE] [-o] [AUDIO-FILE]
termios voices [-l LANGUAGE]
```

`record` records from the microphone for `SECONDS` (default 10, at most 600)
into an AAC (`.m4a`) or PCM (`.wav`) file. `listen` transcribes speech from the
microphone for up to `SECONDS` (default 10, at most 60), or from an audio file
in the guest, and prints the text and its timed segments; `-o` requires
recognition on the device, so no audio is sent to Apple, and fails where the
language does not support that. `voices` lists the voices `termios say -l`
can use. The first use of the microphone and of speech recognition each ask
for permission. Recording and listening need TermiOS in the foreground (exit
3 otherwise), since the app does not declare background audio.

## termios torch, termios brightness, termios audio

```sh
termios torch on | off | LEVEL | status
termios brightness [LEVEL]
termios audio
```

`torch` switches the camera light (a `LEVEL` from 0.01 to 1) and reports its
state. `brightness` prints the screen brightness or sets it from 0 to 1; iOS
applies the setting only while TermiOS is in front. `audio` prints the output
volume, the audio session category and the current input and output route.
None of these needs a permission.

## termios sensor, termios network

```sh
termios sensor [-p]
termios network
```

`sensor` prints one reading of the device's attitude, gravity, acceleration,
rotation rate, calibrated magnetic field and heading where available, and the
proximity sensor; `-p` adds the barometric pressure in kilopascals, which asks
for motion access the first time. `network` prints each network interface with
its addresses and the current path: whether it is satisfied and uses Wi-Fi,
cellular or a wired link, and whether it is expensive or constrained. The
Wi-Fi network name needs an entitlement a free developer account does not
have, so it is not reported.

## termios auth

```sh
termios auth [-b] REASON...
```

Asks the device owner to authenticate with Face ID, Touch ID or the device
passcode (`-b`: biometrics only), showing "A Linux program asks:" followed by
the reason. Exits 0 only when the owner authenticated, 1 when they cancelled
or failed, and 3 when TermiOS is not in the foreground. A script can use it to
confirm a step with the person holding the phone:

```sh
termios auth "Deploy to production?" && ./deploy.sh
```

## termios secret

```sh
termios secret set NAME        # value from stdin, or a secure prompt
termios secret get NAME
termios secret delete NAME
termios secret list
```

Stores small secrets (up to 64 KiB) in the iOS Keychain of this device, for
example tokens a guest program should not keep in a file. `get` prints the
value only after the device owner authenticates, every time; `list` prints
names, never values. Names are letters, digits, `.`, `_` and `-`.

What it protects against: other apps, device backups and transfers to another
phone (items are kept on this device only), and someone who has the unlocked
phone but not the owner's face, finger or passcode, since every `get` asks.
What it does not protect against: any guest program can run `termios secret
get`, so a malicious program can ask for a secret and receive it if the owner
approves the prompt without thinking; once printed, the value is in the
guest's memory, pipes and possibly its files; and any guest program can
replace or delete a secret, or read the list of names.

## termios download

```sh
termios download [-o FILE] [-T SECONDS] URL
termios download --list
termios download --collect ID FILE
termios download --forget ID
```

Downloads an `http` or `https` URL with a background transfer, which iOS
continues while TermiOS is suspended or even after it has been closed. The
command waits for the transfer and copies the result to `FILE` (by default the
last part of the URL, in the current directory), then prints its id, path and
size. With `-T SECONDS` it stops waiting after that long and prints the id;
the transfer continues. A transfer that finishes with no command waiting stays
in the app's storage for up to seven days and posts a notification; copy it
into the guest with `--collect ID FILE`, list transfers with `--list`, and
delete one with `--forget ID`. A status of 400 or more counts as a failure.

## termios install-ipa

```sh
termios install-ipa [--via share|livecontainer|sidestore] [--launch] FILE
```

Hands an app package (`.ipa`) built in the guest to an installer app. The
command first copies `FILE` through the guest filesystem, checks that it is a
zip archive containing `Payload/NAME.app/Info.plist`, and reads the bundle
identifier, name and version from it natively.

With `--via share`, the default, it presents the system open-in menu for the
package, as `termios open-in` does; choosing an installer there is the user's
own decision.

With `--via livecontainer` or `--via sidestore`, it uses the installer's
install link, `SCHEME://install?url=URL`, which lets the installer download
the package without asking (LiveContainer) or with its own question
(SideStore). Because that installs native code, the command first shows a
native confirmation every time, titled "Install with LiveContainer?" (or
SideStore), listing the name, bundle identifier, version, size and the first
16 hexadecimal digits of the SHA-256 of the copy. Cancel is the preferred
button, and Install only becomes enabled after a moment. After confirmation
it serves exactly that copy:

- on `127.0.0.1` only, on a port chosen by the system;
- under a path with 128 random bits, answering only `GET` for that path;
- only to requests whose `Host` header is exactly `127.0.0.1:PORT` and that
  carry no `Origin` header, so web pages and renamed hosts are refused;
- once: after one complete transfer, or 60 seconds, the listener closes;
- holding a background task, so TermiOS is not suspended during the switch to
  the installer or the transfer.

With `--launch` and LiveContainer, once the download is complete and TermiOS is
back in the foreground, the command opens the launch link
`livecontainer://livecontainer-launch?bundle-name=BUNDLE_ID.app`.

The command prints one JSON object with `bundle_id`, `app_folder`, `name`,
`version`, `size`, `sha256`, `via`, `installers` (which of `livecontainer`,
`livecontainer2`, `livecontainer3` and `sidestore` can be opened), `confirmed`,
`opened`, `launch_url`, `bytes_served`, `requests`, `download_complete`,
`first_request_s`, `download_s` and `launch_opened`, as far as they apply.

| Status | Meaning |
|---|---|
| 0 | The installer downloaded the whole file (with `share`: the file was handed over). |
| 1 | The confirmation or the open-in menu was cancelled, or the system did not open the install link. |
| 2 | Usage error, a missing file, or a file that is not an app package. |
| 3 | TermiOS was not in the foreground. |
| 4 | No answer to the confirmation, or no complete download within 60 seconds. |
| 6 | Another command is showing a sheet or alert. |

Unverified on a device: the install-link and launch-link formats and
behaviour come from reading the installers' source, not from their
documentation. The launch-link folder name is normally the bundle identifier
followed by `.app` but can differ. For an installer that is slow to start the
download, turn on `termios keepalive` first.

## termios serve

```sh
termios serve [-p PORT] [-a] [DIRECTORY]
```

Serves the files under `DIRECTORY` (by default the current directory) over
HTTP on `127.0.0.1:PORT` (default 8000) until interrupted, so a page can be
shown with `termios preview` or tested with `termios web` without installing
a web server package. It prints one JSON line with `serving`, `url` and
`all_interfaces` once it listens. `-a` listens on all interfaces instead,
which makes the files reachable from other devices on the network.

It answers `GET` and `HEAD` only, maps a path ending in `/` or naming a
directory to its `index.html`, refuses paths containing `..`, sets the content
type from the file extension, sends `Cache-Control: no-store` and closes each
connection after one response. Files are read through the guest filesystem,
up to 256 MiB each, so symbolic links resolve as they do for Linux programs.
Ctrl-C or `kill` stops it.

```sh
termios serve ~/site &
termios preview http://127.0.0.1:8000/
```

## termios facts, termios selftest

```sh
termios facts
termios selftest [--interactive] [--resume] [--no-memory] [--quick]
termios doctor ...
```

`termios facts` prints the app's own facts as one JSON object: device and iOS,
the code signature and its entitlements as installed, the app-group container,
data protection, memory, permission states and keep-alive. `termios selftest`,
also `termios doctor`, checks what works on the device and writes a report to
`~/termios-selftest-RUN.json` and `.txt`. Both are described in
[SELFTEST.md](SELFTEST.md).

## Clipboard

The terminal already exposes the iOS clipboard as the device `/dev/clipboard`,
so TermiOS adds no clipboard commands:

```sh
echo hello > /dev/clipboard   # copy
cat /dev/clipboard            # paste
```

## Location

Reading `/dev/location` prints the device position as `latitude,longitude`
lines. The first read asks for location permission.
