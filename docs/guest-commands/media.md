# Photos, camera, contacts, scanning and audio

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios pick

```sh
termios pick [-v | -a] [-n COUNT] [-T SECONDS] DIRECTORY
```

Shows the system photo picker and copies the photos (videos with `-v`, either
with `-a`) the user picks, up to `COUNT` (default 1, at most 50), into
`DIRECTORY` in the guest, without overwriting existing files. The picker runs
outside TermiOS and gives the app only what the user picks, so no photo
library permission is involved. Prints `{"files": [...]}` with the guest
paths; exits 1 when the picker is cancelled.

## termios camera

```sh
termios camera [-c] [-T SECONDS] [FILE.jpg | FILE.png]
```

Takes a photo with the camera and saves it to `FILE` as JPEG, or PNG when the
name ends in `.png`. With `-c` it also reads barcodes and QR codes in the
photo and reports them; a file is then optional. The first use asks for camera
access. Prints the file, its size, the image dimensions and, with `-c`, the
`codes` found.

## termios contacts

```sh
termios contacts [-m] [-T SECONDS]
```

Shows the system contact picker and prints the contact the user picks (several
with `-m`) as JSON: names, organisation, phone numbers and email addresses. The
picker runs outside TermiOS, so no contacts permission is involved and only
the chosen contacts are returned.

## termios scan

```sh
termios scan [-T SECONDS] FILE.pdf
```

Opens the system document scanner, which finds page edges and corrects
perspective, and saves the scanned pages as a PDF.

## termios ocr, termios barcode

```sh
termios ocr [-f] [-l LANGUAGE] IMAGE
termios barcode IMAGE
```

Recognise text, or barcodes and QR codes, in an image file from the guest,
on the device. `ocr` prints the whole text and each line with its confidence
and bounding box; `-f` trades accuracy for speed and `-l` names a recognition
language such as `en-US`. `barcode` prints each code's symbology and content.
Boxes are fractions of the image, measured from the top left. This lets a
program read a screenshot, for example one saved by `termios web snapshot`.

## termios record, termios listen, termios voices

```sh
termios record [-d SECONDS] FILE.m4a | FILE.wav
termios listen [-d SECONDS] [-l LANGUAGE] [-o] [AUDIO-FILE]
termios voices [-l LANGUAGE]
```

`record` records from the microphone for `SECONDS` (default 10, at most 600)
into an AAC (`.m4a`) or PCM (`.wav`) file. `listen` transcribes speech from the
microphone for up to `SECONDS` (default 10, at most 60), or from an audio file
in the guest, and prints the text and its timed segments; `-o` requires
recognition on the device, so no audio is sent to Apple, and fails where the
language does not support that. `voices` lists the voices `termios say -l`
can use. The first use of the microphone and of speech recognition each ask
for permission. Recording and listening need TermiOS in the foreground (exit
3 otherwise), since the app does not declare background audio.
