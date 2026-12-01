# Notifications, keep-alive and downloads

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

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

## termios download

```sh
termios download [-o FILE] [-T SECONDS] URL
termios download --list
termios download --collect ID FILE
termios download --forget ID
```

Downloads an `http` or `https` URL with a background transfer, which iOS
continues while TermiOS is suspended, and after iOS ends TermiOS to reclaim
memory; a force quit from the app switcher cancels it (`--list` then shows it
as failed). The command waits for the transfer and copies the result to
`FILE` (by default the last part of the URL, in the current directory; that
default never replaces an existing file, so name the output with `-o`
instead), then prints its id, path, size, HTTP status and `final_url`, the
URL that answered after any redirects, which iOS follows without asking.
With `-T SECONDS`, or when Ctrl-C is pressed, it stops waiting and prints the
id; the transfer continues. A transfer that finishes with no command waiting
stays in the app's storage (excluded from backups) for up to seven days and
posts a notification, if notifications were allowed earlier, for example by
`termios notify`; copy it into the guest with `--collect ID FILE`, list
transfers with `--list`, and cancel and delete one with `--forget ID`. A
status of 400 or more counts as a failure.

Limits: a transfer stops when it passes 2 GiB, and at most eight run at once.
No cookies, credentials or cache are kept between downloads. Plain `http://`
works only for local addresses; App Transport Security refuses it for public
hosts (error -1022). Ids are random UUIDs, and any guest program can list,
collect or forget any download.
