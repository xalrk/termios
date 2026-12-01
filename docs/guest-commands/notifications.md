# Notifications, keep-alive and downloads

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios notify

```sh
termios notify [-t TITLE] [--subtitle TEXT] [--id ID] [--group NAME] [--sound default|none] [--silent]
               [--level active|passive] [--badge N] [--progress N[/T]|N%] MESSAGE...
termios notify --ask QUESTION --option LABEL... [--reply [--reply-label L] [--placeholder P]]
               [--no-auth] [--wait SECONDS] [--json]
termios notify --collect ID [--wait SECONDS] [--json]
termios notify --list | --remove ID | --clear
```

Posts a local notification with the words of `MESSAGE` as its body and
`TITLE` as its title (default `TermiOS`). The fixed subtitle "From a Linux
program" marks its origin; `--subtitle` text follows it. The first use asks for permission to
show notifications. Notifications appear while TermiOS is in the foreground as
well. The command returns 0 once the notification is scheduled, 1 when
notifications are not allowed or the system reports an error, and 2 for a
usage error.

```sh
make && termios notify -t build "finished with status $?"
```

`--ask` questions, with up to four options or a typed reply, are answered from
the lock screen; see [Background work](../BACKGROUND.md#notifications-that-ask).
`--wait` waits for the answer (0 waits without a limit) and `--collect` reads it
later. Exit status: 0 for an answer or a posted notification, 1 when the
notification is dismissed, opened without an answer, or refused, 2 for a usage
error and 4 on timeout.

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

`termios keepalive` keeps TermiOS running in the background with location, a
silent audio session and, on iOS 26, a continued-processing task. MODE is auto
(default), location, audio, continued, both, off or a list. `doctor` explains
why TermiOS is or is not protected. `termios-busy run -- COMMAND` holds the app
while COMMAND runs and notifies when it ends; `termios-wake-lock` and
`termios-wake-unlock` are aliases of on and off. Reading `/dev/location` needs
`location-data on`, confirmed in TermiOS. Status files and the event log are
under `/run/termios`. See [Background work](../BACKGROUND.md).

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
