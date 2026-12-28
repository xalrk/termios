# Links, sharing and other apps

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios open, xdg-open

```sh
termios open [-a] [--] URL
xdg-open [-a] URL
```

Opens an `http` or `https` URL in the system browser. Programs that open a
sign-in page through `xdg-open` reach the same handler. With `-a`, a URL with
another app's scheme, such as `mailto:`, is opened as well, in the app
registered for it.

Some schemes are always refused, with or without `-a`, because they run
actions or install software, or reach settings or Termios itself:
`shortcuts`, `workflow`, `livecontainer`, `livecontainer2`,
`livecontainer3`, `sidestore`, `altstore`, `altstore-classic`,
`itms-services`, `itms-beta`, `apple-magnifier` (TrollStore), `esign`,
`scarlet`, `feather`, `ksign`, `gbox`, `prefs`, `app-prefs`, `termios`,
`ictrl`, `file`, `javascript`, `data`, `blob`, and `about`. The app's
permission check refuses the same list. No list of installers can be
complete; to close the gap, use a permission policy that allows only chosen
schemes. Shortcuts and installers are reached only through `termios shortcut`
and `termios install-ipa`.

Refused schemes, other schemes without `-a`, file paths, and malformed URLs
exit with status 2. The command returns 0 when the system opens the URL, 1
when the system declines (for example when no app handles the scheme), and 0
with a message when the system gives no answer within 10 seconds. Links tapped
in the terminal follow the same rules as `termios open` without `-a`.

## termios sms

```sh
termios sms -n NUMBER[,NUMBER...] [-T SECONDS] [--] [TEXT...]
```

Opens the Messages sheet with the numbers and `TEXT` (or, without `TEXT`,
standard input) filled in, for the user to send or cancel. The numbers follow
the rules of `termux-telephony-call`: digits with an optional leading `+`,
spaces and hyphens dropped, at most 32 digits each, no `*` or `#` (service
codes), at most 10 numbers. The text loses control characters except newlines
and tabs, and has at most 2000 characters. Anything else is a usage error (2).

The command needs the same permission as opening an `sms:` link with
`termios open -a`: `open.scheme` with `sms` in its list, which is off until
the user adds it. When refused, the command exits 5 before anything is shown.
It exits 0 when the message was sent, and 1 when the message was cancelled or
could not be sent, or the device cannot send text messages (as in the
simulator), with one line on standard error saying which.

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
means Termios was not in the foreground.

## termios open-in

```sh
termios open-in [-T SECONDS] FILE
```

Presents the system menu of apps that can open the file, and hands a copy of
it to the app the user picks. The command returns 0 once the file is being
sent to an app, 1 when the menu was dismissed, no installed app can open the
file, or the user chose an action that is not an app (such as saving to
Files), 2 for a missing file, and 3 when Termios was not in the foreground. The
temporary copy is kept for a minute after the menu closes so the receiving app
can read it.

## termios shortcut

```sh
termios shortcut [-i TEXT | -f FILE | -p] [-w SECONDS] [--] NAME
```

Runs the shortcut called `NAME` in the Shortcuts app with the documented
`shortcuts://x-callback-url/run-shortcut` URL and prints its text output.

| Option | Effect |
|---|---|
| `-i TEXT` | Gives the shortcut `TEXT` as its input. |
| `-f FILE` | Gives it the contents of `FILE` as text. |
| `-p` | Gives it the clipboard as its input. |
| `-w SECONDS` | Waits this long for the result (default 120). |
| `--` | Ends the options, for a name that starts with `-`. |

At most one of `-i`, `-f`, and `-p` can be given, and exactly one name; options
may come before or after it. Input travels inside the URL and is limited to
64 KiB; for more, write it to the clipboard and pass `-p`:

```sh
cat report.txt > /dev/clipboard && termios shortcut -p "Save Report"
```

Shortcuts comes to the foreground while the shortcut runs and returns to
Termios through the app's `termios://` URL scheme when it finishes. The
command then prints the shortcut's text output, which Shortcuts returns as
the `result` parameter of its success callback. Termios has to be in the
foreground when the command starts. Each run asks for the `shortcut`
permission, per shortcut name ([permission policy](../GUEST_POLICY.md)).

| Status | Meaning |
|---|---|
| 0 | The shortcut finished; its text output, if any, is printed. |
| 1 | The user cancelled the shortcut. |
| 2 | The shortcut reported an error (printed on stderr), Shortcuts could not be opened, or a usage error. |
| 3 | Termios was not in the foreground. |
| 4 | No callback within `SECONDS` (default 120). |

Only text output comes back, so a shortcut that should return a result has to
end with an action that outputs text, such as Stop and Output. The output is
limited to 1 MiB, cut at a character boundary. When the guest's stdout is a
terminal, control characters other than newline and tab are removed, since the
output can come from anywhere the shortcut fetched it. Callbacks with an
outcome other than success, cancel, or error are ignored. While Shortcuts is
in front, Termios keeps running only if `termios keepalive` is on; otherwise
the waiting command resumes when Termios returns.

The other direction, Shortcuts and automations running Linux commands, is
described in [Shortcuts](../SHORTCUTS.md), with examples of both.

## termios install-ipa

```sh
termios install-ipa [--via share|livecontainer|sidestore] [--launch] FILE
```

Hands an app package (`.ipa`) built in the guest to an installer app. The
command first copies `FILE` through the guest filesystem, checks that it is a
zip archive containing `Payload/NAME.app/Info.plist`, and reads the bundle
identifier, name, and version from it natively. It refuses (status 2) an
archive an installer might read differently from this check: a ZIP64
archive, entries listed twice, more than one app folder under `Payload/`,
entry names with `..`, a leading `/`, or a backslash, data after the end of
the archive, an Info.plist over 4 MiB (64 KiB compressed), and a bundle
identifier that is not plain letters, digits, `.`, and `-`.

With `--via share`, the default, it presents the system open-in menu for
that same checked copy, as `termios open-in` does; choosing an installer
there is the user's own decision.

With `--via livecontainer` or `--via sidestore`, it uses the installer's
install link, `SCHEME://install?url=URL`, which lets the installer download
the package without asking (LiveContainer) or with its own question
(SideStore). Because that installs native code, the command first shows a
native confirmation every time, titled "Install with LiveContainer?" (or
SideStore). The confirmation lists the bundle identifier first, then the name,
version, size, and the first 16 hexadecimal digits of the SHA-256 of the copy,
each on one line (line breaks and control characters in the package's text are
removed), and says when `--launch` will start the app afterwards. Cancel is
the preferred button, and Install only becomes enabled after a moment.

The copy is opened once and its path removed before the confirmation, so the
bytes served are exactly the bytes checked and hashed. After confirmation the
command serves them:

- on `127.0.0.1` only, on a port chosen by the system;
- under a path with 128 random bits, answering only `GET` for that path; the
  random path is what keeps web pages out;
- only to requests whose `Host` header is exactly `127.0.0.1:PORT` and that
  carry none of the `Origin`, `Referer`, and `Sec-Fetch-*` headers browsers add
  to requests a page starts;
- with each request header due within 5 seconds, so a client trickling bytes
  cannot hold the listener;
- once: after one complete transfer, or 60 seconds, the listener closes, and
  Ctrl-C stops a transfer in progress;
- holding a background task, so Termios is not suspended during the switch to
  the installer or the transfer; if iOS ends that time, the transfer stops.

With `--launch` and LiveContainer, once the download is complete and Termios is
back in the foreground, the command opens the launch link
`livecontainer://livecontainer-launch?bundle-name=BUNDLE_ID.app`.

The command prints one JSON object with `bundle_id`, `app_folder`, `name`,
`version`, `size`, `sha256`, `via`, `installers` (which of `livecontainer`,
`livecontainer2`, `livecontainer3`, and `sidestore` can be opened), `confirmed`,
`opened`, `launch_url`, `bytes_served`, `requests`, `download_complete`,
`first_request_s`, `download_s`, and `launch_opened`, as far as they apply.

| Status | Meaning |
|---|---|
| 0 | The installer downloaded the whole file (with `share`: the file was handed over). |
| 1 | The confirmation or the open-in menu was cancelled, or the system did not open the install link. |
| 2 | Usage error, a missing file, or a file that is not an app package. |
| 3 | Termios was not in the foreground. |
| 4 | No answer to the confirmation, or no complete download within 60 seconds. |
| 6 | Another command is showing a sheet or alert. |

The install-link and launch-link formats and behaviour come from reading the
installers' source, not from their documentation. The launch-link folder name
is normally the bundle identifier followed by `.app` but can differ. For an
installer that is slow to start the download, turn on `termios keepalive`
first.
