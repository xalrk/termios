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

## termios-keepalive

```sh
termios-keepalive on
termios-keepalive off
termios-keepalive status
```

iOS suspends an app shortly after it leaves the foreground, which stops every
guest process. `termios-keepalive on` keeps TermiOS running in the background
by keeping location updates active, the only background mode the app declares.
It asks for location permission if none has been given. While it is on, iOS
shows the location indicator in the status bar, and the battery drains faster.
`termios-keepalive off` releases it. Each action prints the state:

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
