# Device information, controls and secrets

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios info

```sh
termios info
```

Prints device and app facts as one JSON object:

| Key | Value |
|---|---|
| `model` | Model identifier, such as `iPhone15,2`. |
| `system_name`, `system_version` | Operating system name and version. |
| `app_version`, `app_build` | TermiOS version and build number. |
| `physical_memory` | Device memory in bytes. |
| `available_memory` | Memory the app can still allocate before iOS terminates it, in bytes. |
| `processor_count`, `active_processor_count` | Processor cores. |
| `thermal_state` | `nominal`, `fair`, `serious` or `critical`. |
| `low_power_mode` | Whether Low Power Mode is on. |
| `battery_level` | 0.0 to 1.0, or `null` when unknown. |
| `battery_state` | `unplugged`, `charging`, `full` or `unknown`. |
| `disk_free`, `disk_total` | Bytes free and total on the app's volume. |
| `disk_available_for_important_usage` | Bytes iOS would make available for important data. |
| `keepalive` | Whether any keep-alive mechanism holds the app. |
| `commands` | The interface version of each subcommand, such as `{"open": 2, "preview": 2, ...}`. A version rises when options, output or exit statuses change in a way a caller may need to detect. |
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
applies the setting only while TermiOS is in front. `audio` prints the output
volume, the audio session category and the current input and output route.
None of these needs a permission.

## termios sensor, termios network

```sh
termios sensor [-p]
termios network
```

`sensor` prints one reading of the device's attitude, gravity, acceleration,
rotation rate, calibrated magnetic field and heading where available, and the
proximity sensor; `-p` adds the barometric pressure in kilopascals, which asks
for motion access the first time. `network` prints each network interface with
its addresses and the current path: whether it is satisfied and uses Wi-Fi,
cellular or a wired link, and whether it is expensive or constrained. The
Wi-Fi network name needs an entitlement a free developer account does not
have, so it is not reported.

## termios auth

```sh
termios auth [-b] REASON...
```

Asks the device owner to authenticate with Face ID, Touch ID or the device
passcode (`-b`: biometrics only), showing "A Linux program asks:" followed by
the reason. Exits 0 only when the owner authenticated, 1 when they cancelled
or failed, and 3 when TermiOS is not in the foreground. A script can use it to
confirm a step with the person holding the phone:

```sh
termios auth "Deploy to production?" && ./deploy.sh
```

## termios secret

```sh
termios secret set NAME        # value from stdin, or a secure prompt
termios secret get NAME
termios secret delete NAME
termios secret list
```

Stores small secrets (up to 64 KiB) in the iOS Keychain of this device, for
example tokens a guest program should not keep in a file. `get` prints the
value only after the device owner authenticates, every time; `list` prints
names, never values. Names are letters, digits, `.`, `_` and `-`.

What it protects against: other apps, device backups and transfers to another
phone (items are kept on this device only), and someone who has the unlocked
phone but not the owner's face, finger or passcode, since every `get` asks.
What it does not protect against: any guest program can run `termios secret
get`, so a malicious program can ask for a secret and receive it if the owner
approves the prompt without thinking; once printed, the value is in the
guest's memory, pipes and possibly its files; and any guest program can
replace or delete a secret, or read the list of names.

## termios facts, termios selftest

```sh
termios facts
termios selftest [--interactive] [--resume] [--no-memory] [--quick]
termios doctor ...
```

`termios facts` prints the app's own facts as one JSON object: device and iOS,
the code signature and its entitlements as installed, the app-group container,
data protection, memory, permission states and keep-alive. `termios selftest`,
also `termios doctor`, checks what works on the device and writes a report to
`~/termios-selftest-RUN.json` and `.txt`. Both are described in
[SELFTEST.md](../SELFTEST.md).
