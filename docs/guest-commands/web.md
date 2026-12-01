# Web preview, web driver and file server

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios preview

```sh
termios preview [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k] [-p] [--] URL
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
| `snapshot FILE.png [--full-page] [--selector CSS]` | Save a PNG of the view, the whole page (up to 16,384 points high) or one element, scrolled into view and clipped to the view. Prints `width` and `height` in pixels. An image that would exceed 16,384 pixels on a side or 48 megapixels is scaled down to fit. For `--full-page` the view is made as tall as the page for a moment, so content sized to the viewport (`100vh`) grows with it. |
| `console [--since N]`, `network [--since N]` | Logged console messages or requests after sequence number `N`. |
| `viewport WxH [--scale S] [--user-agent UA]` | Resize the view (100 to 1,920 points each way, as for `--viewport`) and zoom the page (0.25 to 5). |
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
