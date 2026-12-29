# Device information, controls and secrets

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios info

```sh
termios info
```

Prints device and app facts as one JSON object:

| Key | Value |
|---|---|
| `model` | Model identifier, such as `iPhone15,2`. |
| `system_name`, `system_version` | Operating system name and version. |
| `app_version`, `app_build` | Termios version and build number. |
| `physical_memory` | Device memory in bytes. |
| `available_memory` | Memory the app can still allocate before iOS terminates it, in bytes. |
| `processor_count`, `active_processor_count` | Processor cores. |
| `thermal_state` | `nominal`, `fair`, `serious`, or `critical`. |
| `low_power_mode` | Whether Low Power Mode is on. |
| `battery_level` | 0.0 to 1.0, or `null` when unknown. |
| `battery_state` | `unplugged`, `charging`, `full`, or `unknown`. |
| `disk_free`, `disk_total` | Bytes free and total on the app's volume. |
| `disk_available_for_important_usage` | Bytes iOS would make available for important data. |
| `keepalive` | Whether any keep-alive mechanism holds the app. |
| `commands` | The interface version of each subcommand, such as `{"open": 2, "preview": 2, ...}`. A version rises when options, output, or exit statuses change in a way a caller may need to detect. |
| `features_version` | The version of the `features` map, currently 1. |
| `features` | The optional parts of each subcommand, such as `{"share": ["-t", "-T", "--", "stdin"], "preview": ["-s", "-e", "-w", "-T", "-c", "-k", "-p", "--"], ...}`. |

`features` lets a caller check for an option before using it, instead of
parsing usage text. In each list, an entry starting with `-` is an option,
`--` means the end-of-options marker is accepted, `stdin` means the input can
come from stdin, and any other word is an action or form, such as `get` and
`set` for `clipboard` or `confirm` for `dialog`. Within one `features_version`
entries are only added, never removed or changed in meaning; a removal or a
change of meaning raises `features_version` and the subcommand's version in
`commands`. A subcommand missing from `features` does not exist in that
build.

## termios torch, termios brightness, termios audio

```sh
termios torch on | off | LEVEL | status
termios brightness [LEVEL]
termios audio
```

`torch` switches the camera light (a `LEVEL` from 0.01 to 1) and reports its
state. `brightness` prints the screen brightness or sets it from 0 to 1; iOS
applies the setting only while Termios is in front. `audio` prints the output
volume, the audio session category, and the current input and output route.
None of these needs a permission.

## termios sensor, termios network

```sh
termios sensor [-p] [-s]
termios network
```

`sensor` prints one reading of:

- the device's attitude (how it is turned), relative to magnetic north where
  the device supports that, as `roll`, `pitch`, and `yaw` in radians and as a
  `quaternion` (`w`, `x`, `y`, `z`). Its `frame` is `magnetic_north` (x
  towards magnetic north, z up) or `arbitrary` (x in a fixed horizontal
  direction, on a device without a compass);
- gravity, acceleration, and rotation rate;
- the magnetic field and heading once the compass is calibrated. The command
  waits up to a second for that; both are omitted or `null` otherwise;
- the proximity sensor, read a moment after it is switched on.

`-p` adds the barometric pressure in kilopascals. `-s` (`--steps`) adds the
`steps` counted since midnight, local time, with `steps_available` (false
where the device counts no steps). Each of these options asks for motion
access the first time. The motion readings need no permission and show no
indicator, and they work while Termios is in the background, so any guest
program can take them.

`network` prints each network interface with its addresses, and the current
network path: whether the path is satisfied and uses Wi-Fi, cellular, or a
wired link, and whether it is expensive or constrained. The Wi-Fi network
name needs an entitlement a free developer account does not have, so the name
is not reported.

## termios location

```sh
termios location [--last | --watch] [-T SECONDS]
```

Prints the device position as one JSON object, with what Core Location
reports for it beside the coordinates that `/dev/location` gives:

| Field | Meaning |
|---|---|
| `latitude`, `longitude` | Degrees (WGS 84). |
| `accuracy` | Radius of uncertainty in metres. |
| `altitude`, `vertical_accuracy` | Metres above mean sea level, and its uncertainty. |
| `speed`, `speed_accuracy` | Metres per second. |
| `course`, `course_accuracy` | Direction of travel in degrees from true north. |
| `floor` | The floor of the building, where iOS knows it. |
| `timestamp`, `age` | When the position was taken (ISO 8601, UTC) and how many seconds ago. |
| `precise` | `false` when the user allows Termios only an approximate location. |
| `simulated` | `true` when the position comes from a simulation tool. |

A field iOS has no value for is `null`: no altitude without a satellite fix,
no speed or course while standing still.

Without options the command waits for a position reported after it starts
(not older than 10 seconds) and prints it. `--last` prints the latest
position Termios already has at once when that position is at most 5 minutes
old, and otherwise waits for a new one, so a position taken long before
(perhaps before the permission was given) is never printed. `--watch` prints
one line per new position until it is interrupted or the reader of its output
is gone. Up to 16 positions wait for a slow reader; beyond that the oldest
are dropped and counted on stderr. `-T SECONDS` (default 30, at most 600)
limits the wait for a position, or with `--watch` the wait for the first one;
the command exits 4 when that time passes.

```sh
termios location | jq '{latitude, longitude, altitude}'
termios location --watch | while read -r fix; do echo "$fix" >> track.jsonl; done
```

The command needs the `location` permission, the one that also guards
`/dev/location`. This permission is off by default and is turned on in
Settings > Permissions ([GUEST_POLICY.md](../GUEST_POLICY.md)); the command
exits 5 while it is off. `termios keepalive location-data on` is not needed.
The first use also asks iOS for location access, which needs Termios in the
foreground (exit 3 otherwise); with access refused in Settings the command
exits 1. Like a program reading `/dev/location`, it gets the best accuracy
while it runs and never keeps Termios running in the background by itself.

`--watch` stops with status 5 as soon as the permission no longer allows it:
when the session grant ends, when the setting is lowered so that it would ask
again, or, for a watch approved once, when Termios goes to the background or
the setting is switched off. Any wait stops the same way when
`termios keepalive location-data off` withdraws location data.

## termios ble

```sh
termios ble scan [-d SECONDS] [--service UUID]... [--json]
termios ble info DEVICE [--json] [-T SECONDS]
termios ble read DEVICE CHARACTERISTIC [--service UUID] [--raw] [-T SECONDS]
termios ble write DEVICE CHARACTERISTIC [--service UUID] [--no-response] [-T SECONDS] (--hex HEX | --text TEXT | -)
termios ble notify DEVICE CHARACTERISTIC [--service UUID] [-d SECONDS] [--count N] [--raw] [-T SECONDS]
termios ble uart DEVICE [--service UUID --rx UUID --tx UUID] [-d SECONDS] [-T SECONDS]
```

Uses the phone as a Bluetooth LE central (the side that scans and connects),
through CoreBluetooth. The command finds devices that advertise nearby,
connects to one, and reads, writes, and follows its characteristics (the
values a device offers, grouped into services). A connection lasts exactly as
long as the command that made it: nothing stays connected after the command
ends, is interrupted or killed, or after the reader of its output is gone, and
no command keeps running in the background.

- `scan` lists the devices it hears for `-d SECONDS` (default 5, at most 60),
  one per line: identifier, signal strength in dBm (`-` when unknown),
  `connectable` or `not-connectable` (`-` when unknown), name, and advertised
  services, separated by tabs, the strongest first. `--json` prints one JSON
  array of objects with `identifier`, `name`, `rssi`, `connectable`, and
  `services` (`null` when unknown). `--service UUID` (up to 8) lists only
  devices that advertise one of those services. At most 256 devices are
  listed.
- `info` connects and prints the device's services, each with its
  characteristics and their properties (`read`, `write`,
  `write-without-response`, `notify`, `indicate`, and others), at most 32 of
  each; `--json` prints them as one object.
- `read` prints a characteristic's value as lowercase hex, or the bytes
  themselves with `--raw`.
- `write` writes up to 512 bytes given as `--hex` (`"01 ff"`, `01ff` or
  `0x01`), as `--text`, or read from stdin with `-`, waiting for the device to
  confirm; `--no-response` uses a write without response instead. A write
  larger than the connection takes exits 2.
- `notify` subscribes to a characteristic and prints each value as a line of
  hex (`--raw`: the bytes) until interrupted, for `-d SECONDS` (at most
  86400), or until `--count N` values arrived.
- `uart` passes stdin to the device and the device's bytes to stdout through
  a serial-style service, by default the Nordic UART Service
  (`6E400001-B5A3-F393-E0A9-E50E24DCCA9E`, writes to `6E400002-...`, reads
  from `6E400003-...`); `--service`, `--rx`, and `--tx` name another, all three
  together. Once stdin has ended and everything is sent, the command goes on
  receiving until the device has sent nothing for 1 second, and at most `-T`
  longer; it also ends when interrupted. `-d SECONDS` (at most 86400) runs it
  for that long instead, whatever happens, for a device that takes longer to
  answer. When stdin is a terminal, the command only receives, until
  interrupted or `-d`; pipe input in to send.

DEVICE is an identifier from `scan` (`8A1F...-...`, valid on this phone only)
or `name:TEXT`, the one device that advertises exactly that name, byte for
byte, during a 4-second scan. When no device does, the command exits 9; two or
more, or more than 256 devices nearby (too many to know the name is unique),
are a usage error. A name is chosen by the device itself, and any device
nearby can advertise the same name, so `name:` reaches whichever device
answers to it. The identifier from `scan` names one device on this phone: it
is the safe way to address a device used before, above all for `write` and
`uart`. `scan` prints names cleaned and cut to 64 characters and `…`; for a
longer name, use the identifier.

UUIDs are 4 hex digits (`180F`) or the 36-character form, in either case, and
print in upper case. `--service` picks a characteristic that several services
have; when the device has that service more than once, the first one it lists
is used, and stderr says so.

`-T SECONDS` (default 10, at most 60) limits connecting and each step after
it: listing the services, a read, a write, starting notifications. A device
that needs pairing usually needs a longer `-T`, such as `-T 60`, to leave
time for iOS's pairing prompt.

```sh
termios ble scan --service 180F
termios ble read name:Sensor 2A19                  # battery level, as hex
termios ble write 0F3C1A62-5D0B-4C3E-9A7E-2B1F4D6C8E90 FFE1 --hex "01 ff 00"
termios ble notify name:Sensor 2A37 --count 10
printf 'status\n' | termios ble uart -d 5 0F3C1A62-5D0B-4C3E-9A7E-2B1F4D6C8E90   # 5 s for the answer
termios ble read --raw name:Sensor 2A00 | od -c     # the bytes, shown safely
```

`read --raw`, `notify --raw`, and `uart` pass the device's bytes to stdout
unchanged. On a terminal, that includes any escape sequence the device sends,
and a device nearby can send anything. Leave `--raw` out to get hex, or pipe
the bytes through a filter such as `od -c` before they reach the terminal.

Two exit statuses go beyond the [shared ones](../GUEST_COMMANDS.md), and three
shared ones have particular causes here:

- 8: Bluetooth is off, not allowed for Termios in Settings > Termios, or
  missing on the device.
- 9: the device is not found, does not connect within `-T`, or disconnects.
- 3: Termios is not in the foreground or went to the background, which ends
  every running `termios ble` command.
- 4: a step after connecting (listing the services, a read, a write, starting
  notifications) took longer than `-T`.
- 6: another `termios ble` command is scanning or using the same device, the
  previous connection to the device did not close within `-T`, or 4 devices
  are already connected through `termios ble`.

The command needs the `bluetooth` permission, which is off by default and is
turned on in Settings > Permissions ([GUEST_POLICY.md](../GUEST_POLICY.md));
the command exits 5 while it is off. Nearby devices can reveal where the phone
is, and a program allowed to connect can send them data. The first allowed use
asks iOS for Bluetooth access and waits up to 120 seconds for the answer;
Termios never opens Settings itself. A device that needs pairing makes iOS
show its own pairing prompt, and the command waits for it within `-T`.

Names and services come from the devices themselves: names are cleaned of
control and bidirectional characters and cut to 64 characters followed by `…`,
and values print as hex unless `--raw` is given. When the reader of `notify`
or `uart` falls behind, at most 1024 values wait; beyond that the oldest are
dropped, and stderr says so once.

A running command, `notify` and `uart` included, stops with status 5 as soon
as the permission no longer allows it. A command that was allowed without
asking (at **Always**, or by a session grant) stops once that no longer holds;
one that was allowed once at the prompt stops once the permission is turned
off or safe mode is on.

## termios auth

```sh
termios auth [-b] REASON...
```

Asks the device owner to confirm and authenticate. The command first shows an
alert of Termios's own, "Confirm with your identity?", with the reason on one
line (line breaks and control characters removed, at most 200 characters) and
a Continue button that becomes enabled after a moment. After that, iOS asks
the owner to authenticate with Face ID, Touch ID, or the device passcode
(`-b`: biometrics only). The command exits 0 only when the owner tapped
Continue and authenticated, 1 when they cancelled or failed, 3 when Termios
is not in the foreground, 4 without an answer, and 6 while another sheet or
alert is shown.

Authentication alone proves only that the owner was present: Face ID succeeds
as soon as the owner looks at the phone, which they do while using the
terminal, and shows no reason text on success. The alert and the
authentication together show that the owner read the reason and agreed. Only
the process that ran exactly `/usr/local/bin/termios auth` and read its exit
status learns this. The command protects nothing against guest code, which can
change `PATH`, the script, or the check itself.

```sh
termios auth "Deploy to production?" && ./deploy.sh
```

## termios secret

```sh
termios secret set [-p] NAME   # value from stdin; -p (or no readable stdin): a secure prompt
termios secret get NAME
termios secret delete NAME
termios secret list
```

Stores small secrets (up to 64 KiB) in the iOS Keychain of this device, for
example tokens a guest program should not keep in a file. `get` first shows
Termios's own alert naming the secret, with a Continue button enabled after a
moment. It prints the value only after the owner tapped Continue and then
authenticated with Face ID, Touch ID, or the passcode, every time. `list`
prints names, never values. Names are letters, digits, `.`, `_`, and `-`.

`set` reads the value from stdin; with `-p`, or when stdin cannot be read
(a terminal), it asks in a secure text field instead. More than 64 KiB on
stdin is a usage error (status 2), found before the permission prompt and
never a reason to ask in the text field: the value is read from stdin first,
so the prompt appears only once stdin is closed.

Setting a value needs a device passcode and an unlocked phone. An existing
value is replaced in place, never deleted first, so a `set` that fails leaves
it as it was. Replacing an existing value may ask for Face ID, Touch ID, or
the passcode, since the item is protected by user presence. Exit status 8
means the Keychain cannot be written now (no passcode, or the phone is
locked); errors name the cause where known, for example a signature without
the keychain entitlement (-34018).

The Keychain protects a secret against:

- other apps, device backups, and transfers to another phone (items are kept
  on this device only, as generic passwords readable when unlocked, after user
  presence);
- someone who has the unlocked phone but not the owner's face, finger, or
  passcode, since every `get` asks.

It does not protect a secret against guest programs:

- any guest program can run `termios secret get`, and receives the value if
  the owner continues and authenticates;
- once printed, the value is in the guest's memory, pipes, and possibly its
  files;
- `delete` needs no authentication, so any guest program can delete a secret
  and set a new value under its name;
- `list` shows every name to every guest program.

Items stay in the Keychain when Termios is deleted, and an app re-signed
under another team or bundle identifier cannot see the old ones. A changed
Face ID or Touch ID enrolment does not invalidate them. Ctrl-C ends a waiting
`get`, closing the system prompt.

## termios facts, termios selftest

```sh
termios facts
termios selftest [--interactive] [--resume] [--no-memory] [--quick]
termios doctor ...
```

`termios facts` prints the app's own facts as one JSON object: device and iOS,
the code signature and its entitlements as installed, the app-group container,
data protection, memory, permission states, and keep-alive. `termios selftest`,
also `termios doctor`, checks what works on the device and writes a report to
`~/termios-selftest-RUN.json` and `.txt`. Both are described in
[SELFTEST.md](../SELFTEST.md).
