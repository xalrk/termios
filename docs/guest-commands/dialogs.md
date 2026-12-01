# Dialogs, speech and haptics

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios dialog

```sh
termios dialog confirm [-T SECONDS] MESSAGE...
termios dialog input [-T SECONDS] [-d DEFAULT] MESSAGE...
termios dialog choose [-T SECONDS] MESSAGE OPTION...
```

Shows a native alert and waits for the answer. The alert's title is always
"A Linux program asks"; the message appears in its body, shortened to 500
characters and without control or bidirectional formatting characters, and
choices are shortened to 100 characters. Return does not answer Yes. Termios
itself never asks for permissions in an alert with that title.

| Form | Result |
|---|---|
| `confirm` | Exit 0 for Yes, 1 for No. |
| `input` | Prints the entered text and exits 0; exits 1 on Cancel. `-d` fills in a default. |
| `choose` | Prints the chosen option and exits 0; exits 1 on Cancel. |

The command exits 3 when Termios is not in the foreground. It dismisses the
alert and exits 4 when no answer arrives within `-T SECONDS` (default 600).

```sh
if termios dialog confirm "Delete build output?"; then rm -rf build; fi
name=$(termios dialog input -d world "Name to greet") && echo "hello $name"
```

## termios say

```sh
termios say [-n] [-r RATE] [-l LANGUAGE] [TEXT...]
```

Speaks the text, or the text read from stdin when no `TEXT` is given, with the
system voice. `RATE` runs from 0.0 (slowest) to 1.0 (fastest), default 0.5.
`LANGUAGE` is a code such as `en-US` or `fr-FR`; an unknown code is a usage
error, and so is empty text. Speech plays even with the silent switch on, and
lowers other audio while it lasts. Text from several commands is queued and
spoken in turn. The command waits until its speech ends and exits 0, or 1 when
the speech was interrupted or audio could not start; `-n` returns at once.
Speech needs Termios in the foreground: the command exits 3 otherwise, and
speech stops when Termios moves to the background.

## termios haptic

```sh
termios haptic [light|medium|heavy|success|warning|error]
```

Plays an impact (`light`, `medium`, `heavy`; default `medium`) or notification
(`success`, `warning`, `error`) haptic pattern. Haptics play only while
Termios is in the foreground; otherwise the command exits 3.
