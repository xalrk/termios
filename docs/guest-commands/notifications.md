# Notifications, keep-alive and downloads

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios notify

```sh
termios notify [-t TITLE] [--subtitle TEXT] [--id ID] [--group NAME] [--sound default|none] [--silent]
               [--level active|passive] [--badge N] [--progress N[/T]|N%] [--image FILE] MESSAGE...
termios notify --ask QUESTION [--option LABEL...] [--reply [--reply-label L] [--placeholder P]] [--tap]
               [--no-auth] [--wait SECONDS] [--json]
termios notify --collect ID [--wait SECONDS] [--json]
termios notify --list | --remove ID | --clear
```

Posts a local notification with the words of `MESSAGE` as its body and
`TITLE` as its title (default `Termios`). The fixed subtitle "From a Linux
program" marks its origin; `--subtitle` text follows it. The first use asks
for permission to show notifications. Notifications appear while Termios is in
the foreground as well. The command returns 0 once the notification is
scheduled, 1 when notifications are not allowed or the system reports an
error, and 2 for a usage error.

```sh
make; termios notify -t build "finished with status $?"
```

`--image FILE` shows a JPEG, PNG, or GIF image of at most 10 MB from the
guest with the notification. Another type, a larger file, or a file that
cannot be read is a usage error (2), and an image iOS does not take is exit
1. The file is read before anything is posted.

`--ask` questions, with up to four options or a typed reply, are answered from
the lock screen; see [Background work](../BACKGROUND.md#notifications-that-ask).
Each question needs at least one `--option`, `--reply`, or `--tap`. `--wait`
waits for the answer (0 waits without a limit) and `--collect` reads it later.
With `--tap`, a tap on the notification itself also answers, once the tap
brought Termios to the front (within 5 seconds; otherwise it does not count):
the command exits 0 and prints nothing, or `{"kind":"tap","value":""}` with
`--json`.

A question that waits a set time (`--wait` above 0, without `--tap`) keeps the
app's keep-alive busy for that time. One that waits without a limit, or for
a tap, keeps nothing busy: a tap brings Termios to the front, and a button
or a reply reaches the waiting command once iOS starts Termios to deliver
it.

The command exits 0 for an answer or a posted notification, 1 when the
notification is dismissed, opened without an answer, removed (`--remove`),
replaced by another question with the same id, or refused, 2 for a usage error,
and 4 on timeout.

## termios keepalive

```sh
termios keepalive on [MODE] [--for MINUTES]
termios keepalive off
termios keepalive status [--json]
termios keepalive doctor
termios keepalive mode MODE [--while-busy]
termios keepalive set NAME VALUE
termios keepalive job ...
termios keepalive gaps
termios keepalive wait-event [--after SEQUENCE] [--timeout SECONDS] [--json]
termios keepalive memory
termios keepalive last-exit
termios keepalive schedule ...
termios keepalive location-data [on|off]
```

`termios keepalive` keeps Termios running in the background with location, a
silent audio session, and, on iOS 26, a continued-processing task. MODE is auto
(default: audio, and location once permitted), location, audio, continued,
both, off, or a list such as auto,continued. `doctor` explains
why Termios is or is not protected. `termios busy run -- COMMAND` holds the app
while COMMAND runs and notifies when it ends; `termios wake-lock` and
`termios wake-unlock` are aliases of on and off. Reading `/dev/location` needs
`location-data on`, confirmed in Termios. Status files and the event log are
under `/run/termios`, and reading them gives read-only snapshots.
See [Background work](../BACKGROUND.md).

## termios download

```sh
termios download [-o FILE] [-T SECONDS] URL
termios download --list
termios download --collect ID FILE
termios download --forget ID
```

Downloads an `http` or `https` URL with a background transfer, which iOS
continues while Termios is suspended, and after iOS ends Termios to reclaim
memory. A force quit from the app switcher cancels the transfer (`--list` then
shows it as failed).

The command waits for the transfer and copies the result to `FILE`. By default
`FILE` is the last part of the URL, in the current directory; that default
never replaces an existing file, so name the output with `-o` instead. The
command then prints the download's id, path, size, HTTP status, and
`final_url`, the URL that answered after any redirects. A status of 400 or
more counts as a failure.

With `-T SECONDS`, or when Ctrl-C is pressed, the command stops waiting and
prints the id; the transfer continues. A transfer that finishes with no
command waiting stays in the app's storage (excluded from backups) for up to
seven days and posts a notification, if notifications were allowed earlier,
for example by `termios notify`. Copy it into the guest with
`--collect ID FILE`, list transfers with `--list`, and cancel and delete one
with `--forget ID`.

A redirect counts only to the host the download was approved for or to a host
`download` allows now without a prompt. To any other host the download fails,
and the URL it was sent to can be downloaded by itself, which asks. While
Termios runs, such a redirect is not followed; a transfer that finished while
Termios was suspended has already followed it, and its file is discarded.

A transfer stops when it passes 2 GiB, and at most eight run at once.
No cookies, credentials, or cache are kept between downloads. Plain `http://`
works only for local addresses; App Transport Security, iOS's rule for secure
connections, refuses it for public hosts (error -1022). Ids are random UUIDs,
and any guest program can list, collect, or forget any download.
