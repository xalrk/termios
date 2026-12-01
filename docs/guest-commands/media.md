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
outside Termios and gives the app only what the user picks, so no photo
library permission is involved. Prints `{"files": [...], "failed": N}` with
the guest paths and the number of picked items that could not be copied;
exits 1 when the picker is cancelled or none of the picked items could be
copied. Picked photos keep their metadata, including the location where they
were taken.

## termios camera

```sh
termios camera [-c] [-T SECONDS] [FILE.jpg | FILE.png]
```

Takes a photo with the camera and saves it to `FILE` as JPEG, or PNG when the
name ends in `.png`. With `-c` it also reads barcodes and QR codes in the
photo and reports them; a file is then optional. The first use asks for camera
access; with access refused, the command exits 1 instead of showing a black
camera view, and a `FILE` in a directory that does not exist is refused
before the camera opens. PNG photos are stored upright (PNG has no
orientation flag; JPEG keeps it). Prints the file, its size, the image
dimensions and, with `-c`, the `codes` found.

## termios contacts

```sh
termios contacts [-m] [-T SECONDS]
```

Shows the system contact picker and prints the contact the user picks (several
with `-m`) as JSON: names, organisation, phone numbers and email addresses. The
picker runs outside Termios, so no contacts permission is involved and only
the chosen contacts are returned.

## termios scan

```sh
termios scan [-T SECONDS] FILE.pdf
```

Opens the system document scanner, which finds page edges and corrects
perspective, and saves the scanned pages as a PDF with pages 612 points (8.5
inches) wide, one page in memory at a time after the scanner closes.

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
Files are read up to 64 MiB; an image of more than 50 megapixels is decoded
scaled down to about that size.

## termios record, termios listen, termios voices

```sh
termios record [-d SECONDS] FILE.m4a | FILE.wav
termios listen [-d SECONDS] [-l LANGUAGE] [-o | -n] [AUDIO-FILE]
termios voices [-l LANGUAGE]
```

`record` records from the microphone for `SECONDS` (default 10, at most 600)
into an AAC (`.m4a`) or PCM (`.wav`) file, and prints `file`, `seconds` (the
length actually recorded), `requested_seconds`, `stopped` (Stop was tapped),
`interrupted` (the recording ended early on its own, for example because of a
call or a move to the background) and `bytes`.

`listen` transcribes speech from the microphone for up to `SECONDS` (default
10, at most 60), or from an audio file in the guest of at most 256 MiB, and
prints the text, its timed segments, `on_device` and `language`. Recognition
runs on the device whenever the language supports that, so no audio leaves
the phone; for a language that does not, the command fails unless `-n` allows
sending the audio to Apple's servers. `-o` insists on the device (the
default, stated explicitly).

While the microphone is open, both commands show an alert titled "A Linux
program is recording" with a Stop button, which ends the recording early and
keeps what was recorded. Because of that alert they take part in the
one-at-a-time rule for sheets and alerts (exit 6 while another is shown), and
only one command uses audio at a time: `record`, `listen` from the
microphone and `say` exit 6 while another of them holds the audio session
(several `say` commands still queue their speech).

`voices` lists the voices `termios say -l` can use. The first use of the
microphone and of speech recognition each ask for permission. Recording and
listening need Termios in the foreground (exit 3 otherwise), since the app
does not declare background audio. Once permission is granted, iOS shows its
own recording indicator but asks nothing further; the alert above is
Termios's own sign.
