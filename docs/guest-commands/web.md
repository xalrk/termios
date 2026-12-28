# Web preview, diff view, web driver and file server

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios preview

```sh
termios preview [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k] [-p] [--] URL
```

Shows an `http` or `https` page in a sheet, so a program running in the guest
can see what a page it serves looks like, for example
`termios preview http://127.0.0.1:8000/`. The sheet has a web view, a Close
button, the fixed title "Web preview", and the page's host on its own line,
marked "Not secure" for plain HTTP and shortened at the start so the end of
the name stays visible. The app allows plain HTTP to local addresses
(`NSAllowsLocalNetworking`).

| Option | Effect |
|---|---|
| `-s FILE.png` | Save a PNG snapshot of the visible part of the page. |
| `-e JAVASCRIPT` | Evaluate a script after the load and report its value. A script that parses as an expression is awaited when it returns a Promise; anything else runs as statements without awaiting. It runs exactly once. The value has to be JSON-compatible and at most 1 MiB once encoded. |
| `-w SECONDS` | Wait this long after the load finishes before `-e` and `-s`. |
| `-T SECONDS` | Give up on the load after this long (default 30). |
| `-c` | Print each `console.log`, `info`, `warn`, `error`, and `debug` call and each uncaught error or unhandled rejection as a JSON line, such as `{"console":"error","message":"...","origin":"http://127.0.0.1:8000","frame":"main"}`. |
| `-k` | Keep the sheet open after `-s`, `-e`, or `-c` until Close is tapped. |
| `-p` | Use the app's persistent web data store instead of a fresh, empty one. Needs the `web.persistent` permission, which is off by default; the prompt for the host then says that the page has the saved sign-ins. |

With `-s`, `-e`, or `-c` and without `-k`, the sheet closes itself once the
work is done, so the command can run in scripts. Otherwise the command prints
its summary when the page has loaded and returns when Close is tapped or
Ctrl-C is pressed.

The page is treated as untrusted:

- Each run starts with an empty, non-persistent data store: no cookies or
  storage from earlier runs, and nothing kept afterwards. `-p` opts out.
- Navigation is limited to `http`, `https`, and `about:blank`, plus `data:` and
  `blob:` inside frames. A page loaded from a public address cannot navigate
  the main frame to a loopback, private, or link-local address or a `.local`
  name; a page whose own URL is local can. Names that resolve to such
  addresses are not detected. Blocked addresses are listed in the summary.
- A link, redirect, or script that moves the main frame to a host other than
  the one the command was allowed for goes ahead only when that destination
  is already allowed without asking: `preview.local` for a loopback address,
  `preview.remote` for that host (allowed for now, or always). Nothing is
  asked; a refused navigation is listed in the summary. A local page cannot
  take the preview to a remote site this way, as with `termios web`.
- `-e` runs only when the page is still on the allowed host, an `about:` page,
  or a site allowed as above; otherwise `result_error` says the script did
  not run.
- `window.open` and links with `target=_blank` load in the same view, subject
  to the same rules; no second window opens.
- Console messages are cut to 8 KiB each. At most 1,000 messages or 1 MiB are
  queued at a time; the rest are dropped and counted in the summary.
- The title, console text, and script result come from the page and may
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
a step failed, or the sheet was closed before the load finished, 3 when Termios
was not in the foreground, 4 when the load or the whole automated run timed
out, and 6 when another sheet is open.

```sh
python3 -m http.server 8000 &
termios preview -c -w 2 -e 'document.querySelectorAll("a").length' -s page.png http://127.0.0.1:8000/
```

## termios diff

```sh
termios diff [GIT-DIFF-ARGUMENTS...]
termios diff - < FILE.diff
git diff --cached | termios diff -
```

Shows a diff in a sheet made for a phone screen. With git arguments (or
none) it runs `git --no-pager diff --no-color --no-ext-diff` with them in the
guest, as the user's own program, and shows the output. `termios diff -`, or
the program `termios-diff`, reads a unified diff from stdin instead, from
`git diff`, `git show`, `diff -u`, or `diff -ru`. The command waits until
the sheet is closed; its temporary copy of git's output is removed however
the command ends, Ctrl-C included.

The view lists the files with their added and removed line counts as jump
buttons, then each file under a header that folds it away when tapped.
Changed lines are coloured with the terminal theme's red and green, with
the changed words inside them marked; runs of more than eight unchanged lines
show their first and last three, and a tap shows the rest. When the screen
is at least 700 points wide (landscape, iPad), **Side by side** shows the old
and new text in two columns. Renames, copies, mode changes, and new, deleted,
and binary files are labelled; binary contents are not shown. The colours
follow the current theme and accent.

Large diffs stay responsive because the view limits what it draws. Files are
drawn as they scroll near, and a file of more than 3000 lines, like every file
after the first 20,000 lines, waits for a **Show this file** tap. Only the
first 500 files are listed (the view says how many more there are), and a line
longer than 4000 characters is cut for display. Input beyond 4 MiB, about
80,000 lines, is cut at a line end, and the view says so; more than 4 MiB
without a line break is refused. If iOS ends the view's process anyway, the
sheet says so and still closes.

The page is built on the command's own thread, never on the app's main
thread, and one `termios diff` runs at a time: a second one, or one started
while another sheet is open, is refused with status 6 before it reads its
input, and the message says which. A diff whose input stops arriving for 30
seconds gives up with status 4, so a program that never writes cannot keep
`termios diff` to itself.

The page holds the diff as data and shows every part of it as text: a
Content-Security-Policy allows only the view's own script and style, and no
network, images, frames, forms, or navigation, so nothing in a diff can run or
load. Bytes that are not UTF-8 are shown as U+FFFD.

| Status | Meaning |
|---|---|
| 0 | Shown and closed, or no changes (`termios diff: no changes` on stderr). |
| 1 | The view could not be shown, or the input has no line break in its first 4 MiB. With `--exit-code`, 1 also means differences, as in git. |
| 2 | Usage error. |
| 4 | No input arrived for 30 seconds. |
| 5 | Denied by the permission policy (`preview.local`). |
| 6 | Another `termios diff` is reading its input or showing its view, or another sheet is open. |
| 127 | `git` is not installed (`apk add git`). |
| other | git's own failure status, such as 128 outside a repository. |

## termios web

```sh
termios web SUBCOMMAND [--session NAME] [OPTIONS] [ARGUMENTS]
```

Drives a scriptable web view for testing a web app built in the guest. A named
session (default `default`) keeps one page open between commands, so a
program can load a page, act on it, and check the result step by step. Every
subcommand prints one JSON object; failures have `"ok": false`, an `error`
code, and a `message`.

| Subcommand | Effect |
|---|---|
| `open [--headless] [--persistent] [--viewport WxH] [--user-agent UA] URL` | Start a session (or reuse it) and load `URL`. `UA` is `phone`, `desktop`, or a string. `--persistent` needs the `web.persistent` permission, off by default. Reusing a session fails with `session-options-differ` when it was opened with a different `--persistent`, `--viewport`, or `--user-agent`, or is shown while `--headless` is given. |
| `goto URL`, `back`, `forward`, `reload` | Navigate and wait for the load. Same-document navigations (a `#fragment`, `history.pushState` entries) and navigations the rules block finish as soon as the view stops loading. |
| `wait --selector CSS`, `wait --text STRING` | Wait until a visible element matches. |
| `wait --idle` | Wait until the page has loaded and no fetch or XMLHttpRequest has been active for about a second (two checks 0.5 s apart). |
| `wait --ms N` | Sleep (up to 60,000 ms). |
| `click TARGET`, `click --text STRING`, `click --at X,Y` | Scroll the element into view and click it. A disabled element fails with `disabled`; `obscured` is true when another element covers its centre, where a real tap would land. |
| `type TARGET TEXT [--submit]` | Type into a field one character at a time (at most 10,000); `--submit` submits its form. |
| `fill TARGET VALUE` | Set a field's value at once and send `input` and `change` events. |
| `select TARGET VALUE...` | Choose options of a `<select>` by value or label. |
| `scroll [TARGET] [--by DX,DY]` | Scroll an element into view, or the page by an offset (one screen down by default). |
| `press KEY` | Send a key to the focused element: `Enter`, `Tab`, `Escape`, `Backspace`, an arrow key, or one character. Only Enter in an input does anything beyond the key events: it submits the form unless a `keydown` listener cancelled it (`cancelled` is then true). Tab does not move focus and Backspace does not delete. |
| `eval SCRIPT` | Evaluate a script in the page and print its value. A script that parses as an expression is awaited when it returns a Promise; anything else runs as statements and returns the last value. It runs once either way. |
| `text [TARGET]`, `html [TARGET]` | The visible text or the HTML of an element or the page (up to 4 MiB). |
| `query TARGET [--limit N]` | Matching elements with tag, text, attributes, box, visibility, and a reference. |
| `snapshot FILE.png [--full-page] [--selector CSS]` | Save a PNG of the view, the whole page (up to 16,384 points high), or one element, scrolled into view and clipped to the view. Prints `width` and `height` in pixels. An image that would exceed 16,384 pixels on a side or 48 megapixels is scaled down to fit. For `--full-page` the page is drawn as laid out in the view, through a PDF of the page that is turned into the PNG, so the view keeps its size and content sized to the viewport (`100vh`) keeps its height. WebKit makes the PDF in its own process, but Termios parses and draws it in the app's process, fonts and images included; a PDF over 64 MiB or 64 pages is refused, and one full-page snapshot runs at a time in the whole app (a second gets `busy`, status 6). |
| `console [--since N]`, `network [--since N]` | Logged console messages or requests after sequence number `N`. |
| `viewport WxH [--scale S] [--user-agent UA]` | Resize the view (100 to 1,920 points each way, as for `--viewport`) and zoom the page (0.25 to 5). |
| `cookies [--clear]`, `storage [--clear]` | Show or clear the session's cookies, or the page's local and session storage. In a `--persistent` session, which shares the app's store with every site signed in to before, only the cookies of the current page's host are listed or cleared (`"scope": "host"`). |
| `show`, `hide` | Move the session into a sheet, or behind the terminal. |
| `close [--all]`, `sessions` | End sessions, or list them. `close --all` works whatever `--session` says. |

`TARGET` is a CSS selector, or `@N` for an element reference printed by
`query`, `click`, and the other element commands. References are large
numbers that start from a random base on each page, so a reference from an
earlier page fails with `stale-reference` instead of naming another element;
query again after a navigation. The driver works on the main frame only;
frames cannot be targeted.

Element commands fail with `no-such-element`, `not-visible`, `bad-selector`,
`stale-reference`, `disabled`, or `timeout`; navigation fails with
`navigation-failed` or, for a status of 400 or more, `http-error`. Waits
default to 10 seconds and loads to 30, changed with `-T SECONDS`. Session
names are 1 to 32 letters, digits, `.`, `_`, or `-`. Arguments that start with
`-` and a digit (`eval '-1+2'`, `type '#n' -5`) are not options; `--` ends the
options for anything else.

Behaviour and limits:

- A session is shown in a sheet with Close and Hide buttons, or, with
  `--headless`, kept in a window behind the terminal, where it still renders.
  Either way the page runs only while Termios is in the foreground: iOS
  suspends web content in the background. At most four sessions exist at once.
- Every action is checked, as `open` was, against the permission for the
  host of the page shown at that moment: after "Allow Once" the next command
  asks again, and only a session grant ("Allow All Programs for Now") or
  `always` for the host lets commands run without a prompt.
- Each session has its own empty, non-persistent data store unless opened with
  `--persistent`, which uses the data Termios keeps between sessions: sites
  signed in to there are signed in again, and the program's scripts act as
  that account. `--persistent` needs `web.persistent`, and each prompt for such
  a session says "Uses your saved sign-ins".
- The navigation rules of `termios preview` apply to what the page does by
  itself. While the last URL given to `open` or `goto` is public, the page
  cannot move the main frame to a loopback, private, link-local, or shared
  (100.64.0.0/10) address or a `.local` name, and its frames, `fetch`,
  XMLHttpRequest, WebSocket, and images cannot load from such literal
  addresses either. Names that resolve to these addresses are not detected.
  `open` and `goto` themselves can go anywhere, since the guest chose the URL.
- Everything typed into a page, passwords included, is readable by guest
  programs through `eval`, `query` (field values), and `html`; sign in only
  in a session you are driving yourself.
- A page's own requests for the camera, the microphone, or motion sensors
  (`getUserMedia`, `DeviceMotionEvent.requestPermission`) follow the app's
  permissions: they are denied unless `camera`, `record`, or `sensor`
  respectively is allowed now without a prompt (`always`, or a session
  grant), and even then WebKit's own prompt, which names the page's origin,
  asks before anything is shared. A headless session denies them, since
  nobody could answer. Refusals are listed in the activity log. The same
  applies to `termios preview`.
- WebKit offers apps no decision for `navigator.geolocation`. Unless
  `location` is allowed now when the session or preview is created, a script
  at document start takes `navigator.geolocation` away from the page in
  every frame. This is best effort: a frame WebKit runs no user script in
  can still reach it, and then WebKit asks with its own prompt naming the
  origin, after iOS has asked whether Termios may use the location at all.
- Clicks, typing, and key presses are synthetic events. Pages see them as
  untrusted, so features that need a real user gesture (pop-ups, full screen,
  clipboard access, autoplay with sound) may not react.
- `alert`, `confirm`, and `prompt` are answered automatically (dismissed, true,
  default text) and logged as console entries.
- Showing a session's sheet takes its turn with other commands' sheets and
  alerts: `open` (shown) and `show` exit 6 while another is up. `hide` and
  `close` exit 6 while a sheet or alert covers the session, instead of
  tearing it down unanswered. The headless window never takes the keyboard.
- The driver's helpers run in an isolated script world that page scripts
  cannot see. Console and network logs come from wrappers in the page's own
  world around `console`, `fetch`, and `XMLHttpRequest`, plus resource timing
  and the main document's response; they are best-effort, and a page can add
  entries of its own. Each log keeps the newest 1,000 entries and counts what
  it dropped. A page that posts more than 500 messages or 2 MiB in a second
  loses its logging for the rest of the session (a console entry says so).

The exit status is 0 for success, 1 for a page-level failure (as reported in
`error`), 2 for a usage error, 3 when Termios is not in the foreground, 4 for a
timeout, and 6 when another sheet or alert is in the way. Once Termios is in
the background the page is suspended, so commands on a session then time out
(4) rather than exiting 3.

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

## termios serve

```sh
termios serve [-p PORT] [-a] [DIRECTORY]
```

Serves the files under `DIRECTORY` (by default the current directory) over
HTTP on `127.0.0.1:PORT` (default 8000) until interrupted, so a page can be
shown with `termios preview` or tested with `termios web` without installing
a web server package. The command prints one JSON line with `serving`, `url`,
and `all_interfaces` once it listens.

`-a` listens on all interfaces instead, which makes the files reachable from
other devices on the network. This option needs **Allow servers on the local
network** (`net.listen`) in Settings > Permissions, off by default. While the
setting is off, `-a` stops before listening with exit status 5 and one line
naming the setting and `termios permissions open`. When the setting is turned
off while `-a` serves (in Settings, by safe mode, or with
`termios permissions`), the server stops within 0.2 seconds, also with status
5. Without `-a` the setting changes nothing
([Servers on the network](../GUEST_POLICY.md#servers-on-the-network)).

The server answers `GET` and `HEAD` only, maps a path ending in `/` or naming a
directory to its `index.html`, refuses paths containing `..`, sets the content
type from the file extension, sends `Cache-Control: no-store`, and closes each
connection after one response. Files are read through the guest filesystem,
up to 256 MiB each, so symbolic links resolve as they do for Linux programs.
Ctrl-C or `kill` stops it.

```sh
termios serve ~/site &
termios preview http://127.0.0.1:8000/
```
