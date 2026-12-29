# Web apps and iOS apps

Part of the [Termios manual](README.md). The reference pages are
[Web preview, diff view, web driver and file server](../guest-commands/web.md) and
[Building iOS apps](../BUILDING_IOS_APPS.md). The web commands are covered by
the self-test, and the iOS app build runs in CI inside the guest on Linux.

## Serving a web page

Any web server installed in the guest works, and so does the built-in one:

```sh
termios serve ~/site                       # http://127.0.0.1:8000/
termios serve -p 3000 dist                 # another port and directory
python3 -m http.server 8000                # or any other server
```

`termios serve` answers `GET` and `HEAD` for static files until Ctrl-C. It
listens only on `127.0.0.1` unless `-a` is given, which makes the files
reachable from other devices on the same network. `-a` needs **Allow servers
on the local network** in Settings > Permissions, which is off by default.
While the setting is off, the command stops at once with status 5, and turning
the setting off while it serves stops it. Other servers, such as `python3 -m
http.server`, follow the same setting
([Servers reachable from other devices](permissions.md#servers-reachable-from-other-devices)).

## Looking at a page: termios preview

```sh
termios preview http://127.0.0.1:8000/
termios preview -s home.png http://127.0.0.1:8000/
termios preview -c -e 'document.title' http://127.0.0.1:8000/
```

`termios preview` shows the page in a sheet with a Close button and prints a
JSON summary: the final address, title, HTTP status, and load time. `-s` saves
a PNG of the visible part, `-e` evaluates JavaScript and prints the result,
and `-c` prints the page's console messages as JSON lines. With any of those, the
sheet closes by itself when the work is done, so the command can run in a
script.

Each preview starts with empty cookies and storage. `-p` uses the cookies
and sign-ins Termios keeps between sessions instead, and needs **Web
automation with saved sign-ins** (`web.persistent`), which is off by
default. A page loaded from the internet cannot redirect itself to a local
address such as `127.0.0.1`.

## Testing a page: termios web

`termios web` keeps a page open between commands so that a script can act on
it step by step, like a browser driver in a test suite:

```sh
termios web open --headless http://127.0.0.1:8000/
termios web fill 'input[name=email]' test@example.com
termios web click --text 'Sign up'
termios web wait --text 'Welcome'
termios web text h1
termios web snapshot signed-up.png
termios web console
termios web close
```

Every step prints one JSON object with `"ok": true` or an error code such as
`no-such-element` or `timeout`, and exits non-zero on failure, so a shell
script stops at the first failing step with `set -e`. `--headless` keeps the
page behind the terminal, where it still renders; without it, the page is in
a sheet that can be watched. Up to four named sessions (`--session NAME`) can
be open at once. `termios web query`, `eval`, `html`, `network`, `cookies`,
`viewport`, and the other steps are listed in the
[reference](../guest-commands/web.md#termios-web).

Limits worth knowing:

- Pages run only while Termios is in the foreground; iOS pauses web content in
  the background, and steps then time out.
- Clicks and typing are synthetic, so features that need a real tap (pop-ups,
  full screen, sound) may not react.
- Anything typed into a page, passwords included, can be read back by any
  Linux program through `eval`, `query`, and `html`.
- Every step on a page from the network asks again for its host: **Allow
  Once** covers one command, and only **Allow All Programs for Now** or
  `always` for that host lets the following steps run without a prompt.
- A page's own requests for the camera, the microphone, or motion sensors are
  refused unless that capability is allowed without a prompt, and WebKit then
  still asks. Pages do not get `navigator.geolocation` while **Location
  data** is off. This removal is best effort, since a frame WebKit runs no
  script in can still reach `navigator.geolocation`.

The screenshots that `snapshot` saves can be read by `termios ocr` to check
text that only appears as an image.

## Building small iOS apps in the guest

`tools/ios-app-build` in the Termios repository builds small iOS apps from
Objective-C, C, and C++ with Alpine's `clang` and `ld64.lld`, without a Mac,
Xcode, or Apple's SDK. The tool is not installed in the guest; fetch it with
the repository:

```sh
apk add git clang lld python3
git clone --depth 1 https://github.com/xalrk/termios.git
cd termios/tools/ios-app-build
./ios-app-build samples/Hello              # writes samples/Hello/build/Hello.ipa
termios install-ipa samples/Hello/build/Hello.ipa
```

The compiler toolchain takes about 474 MiB. The samples took 6 to 12 seconds
to build in the guest on a fast Linux server; expect more on a phone.

The built app carries no real signature: `termios install-ipa`
hands it to an installer app such as SideStore or LiveContainer, which signs
and installs it. Apps are limited to code-built interfaces (no storyboards or
asset catalogs), no Swift, no C++ standard library headers, and only the
iOS APIs declared in the project's small SDK, which can be extended. See
[Building iOS apps](../BUILDING_IOS_APPS.md).
