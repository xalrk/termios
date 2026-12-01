# Guest commands

TermiOS provides a few commands that let programs in the Linux guest reach iOS
services. They are registered at startup as in-process
[native offload](NATIVE_OFFLOAD.md) handlers in the `iSH-ARM64` reference apps.
For each command the app creates a placeholder file in `/usr/local/bin` when no
file exists there, so the shell finds it through `PATH`; an existing file is
never changed. The placeholder only runs if the app could not handle the
command, and then exits with status 127.

The commands run on the calling guest task with the legacy handler contract.
Arguments that begin with `/` arrive as host paths, and guest signals such as
Ctrl-C do not interrupt them.

## termios-open, xdg-open

```sh
termios-open URL
xdg-open URL
```

Opens an `http` or `https` URL in the system browser. Programs that open a
sign-in page through `xdg-open` reach the same handler. Other schemes, file
paths and malformed URLs are refused with exit status 2. The command returns 0
when the system opens the link, 1 when it declines, and 0 with a message when
the system gives no answer within 10 seconds.

## termios-notify

```sh
termios-notify [-t TITLE] MESSAGE...
```

Posts a local notification with the words of `MESSAGE` as its body and
`TITLE` as its title (default `TermiOS`). The first use asks for permission to
show notifications. Notifications appear while TermiOS is in the foreground as
well. The command returns 0 once the notification is scheduled, 1 when
notifications are not allowed or the system reports an error, and 2 for a
usage error.

```sh
make && termios-notify -t build "finished with status $?"
```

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
