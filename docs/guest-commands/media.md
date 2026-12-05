# Photos, camera, contacts, scanning and audio

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses and cancellation rules are described.

## termios pick

```sh
termios pick [-v | -a] [-n COUNT] [-T SECONDS] [--jpeg | --png] [--max-edge PIXELS]
             [--strip-location] DIRECTORY
```

Shows the system photo picker and copies the photos (videos with `-v`, either
with `-a`) the user picks, up to `COUNT` (default 1, at most 50), into
`DIRECTORY` in the guest, without overwriting existing files. The picker runs
outside Termios and gives the app only what the user picks, so no photo
library permission is involved. Prints `{"files": [...], "failed": N}` with
the guest paths and the number of picked items that could not be copied;
exits 1 when the picker is cancelled or none of the picked items could be
copied. Without the options below, picked photos arrive exactly as stored,
usually HEIC, with all their metadata, including the location where they were
taken.

| Option | Effect on each picked still image (videos are never changed) |
|---|---|
| `--jpeg`, `--png` | Converts it to JPEG (quality 0.85) or PNG, keeping the original name with the new extension. |
| `--max-edge PIXELS` | Scales it down so the longer edge is at most `PIXELS` (16 to 16384); smaller images keep their size. |
| `--strip-location` | Removes the location and other identifying metadata (below). |

A converted or scaled image is written upright (the orientation is applied to
the pixels) and keeps only its capture time and camera settings: no location
unless it was asked for, no maker notes, comments, serial numbers or
embedded thumbnails. Transparent parts become white in a JPEG. Images of
more than 64 megapixels are not decoded, and an image written is at most 50
megapixels.

`--strip-location` alone never re-encodes. It copies the file with the same
pixels and metadata, less the GPS position (in EXIF and XMP), the IPTC and
XMP place names (city, state, country, sub-location and the IPTC Extension
location structures), camera and lens serial numbers and the camera owner's
name, then reads the copy back to check. A maker's own notes (Apple's
MakerNote, for example) usually stay; they hold no GPS position. When ImageIO cannot
copy a format that way, the file arrives unchanged instead. Tested with
macOS's ImageIO, which iOS shares (`tests/guest-commands/image.m`): JPEG and
HEIC lose all of these without re-encoding; PNG keeps its GPS and TIFF its
serial numbers, so those arrive unchanged; formats ImageIO cannot write
(WebP, camera RAW such as ProRAW DNG) always arrive unchanged. Images with
several frames are copied the same way.

Images ImageIO cannot read, images too large to decode, and files the
location could not be removed from arrive unchanged; with any of these
options the output lists them in `"unconverted": [{"name": ..., "reason":
...}]`. For programs that cannot open HEIC, or that send images elsewhere,
`--jpeg --max-edge 2048 --strip-location` is a good combination; large images
are also slow to process under the interpreter.

Without options `termios pick` behaves as before, so scripts that rely on the
original files are not affected.

### Shared photos and videos

Files sent through the share sheet or dropped on the terminal land in
`~/Inbox` and follow two settings in Settings > Shared Photos instead:

- **Convert Shared Photos to JPEG** (off by default) converts still images as
  `--jpeg` does.
- **Remove Location from Shared Photos** (on by default, since a shared photo
  is often passed on by a program without the user thinking of its location)
  treats still images as `--strip-location` does. Images are recognised by
  their extension or, without one, by their first bytes. Movies (QuickTime
  and MPEG-4, the video half of a Live Photo included) are copied without
  their location and other identifying metadata through AVFoundation's
  pass-through export, which does not re-encode them.

A movie's copy is read back, the file's and each track's metadata in every
format AVFoundation reads, before it is used. When the location cannot be
removed (a format that cannot be copied without re-encoding, a movie
AVFoundation cannot export or whose copy still names a place, a folder or
bundle, which is never changed, or another of the user's own image jobs
still running after five seconds), the file is imported unchanged and the
notice that reports the import says so. Movies are never converted to JPEG.

## termios convert-image

```sh
termios convert-image [--jpeg | --png] [--max-edge PIXELS] [--strip-location] INPUT OUTPUT
```

Converts an image file already in the guest, natively and at full speed, with
the same options and rules as `termios pick`. Without `--jpeg` or `--png`,
an `OUTPUT` ending in `.jpg`, `.jpeg` or `.png` names the format, and other
names keep the input's format; an option that disagrees with the extension
is a usage error. `INPUT` and `OUTPUT` may be the same file: the new file is
written beside `OUTPUT` and renamed over it, so a failed write leaves
`OUTPUT` as it was. A symlink `OUTPUT` is written through in place, as `cp`
does, and so is a file in a directory where nothing new may be created.

The image is decoded inside the app, so only JPEG, PNG, HEIC/HEIF, GIF and
WebP files are opened, checked by their first bytes and by ImageIO's reading
of the type before anything is decoded; files are read up to 32 MiB; and
images of more than 64 megapixels are refused.

Image work that programs ask for (`convert-image`, `ocr`, `barcode` and the
clipboard's images) runs one job at a time, holding its turn from before it
reads its input until it has written its output, so the memory it takes is
bounded whatever programs do. At most four more wait in line, first come,
first served; further ones are refused at once with status 6. The user's own
image work (shared and dropped files, `termios pick`) has a turn of its own
and never waits behind programs.

It needs the `vision` capability, like `ocr` and `barcode`, so turning Image
recognition off in Settings > Permissions, or safe mode, stops it. Exits 1
when the image cannot be read, converted or written, 2 for a usage error, 5
when denied and 6 when too many image jobs are waiting.

```sh
termios convert-image IMG_0001.HEIC IMG_0001.jpg
termios convert-image --max-edge 1600 --strip-location photo.jpg small.jpg
```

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
termios ocr [--json] [--fast] [--lang LANGUAGE[,LANGUAGE...]] IMAGE | -
termios barcode IMAGE | -
```

Recognise text, or barcodes and QR codes, in an image file from the guest,
or in an image read from stdin when the name is `-`, on the device. Nothing
leaves the phone and iOS asks no permission; the `vision` capability covers
both commands, on by default since they only read a file the program names.

`ocr` prints the recognised text, one line for each line found in the image,
in reading order, and nothing for an image without text. `--json` prints one
object instead: `text` (the lines joined with newlines), `lines` with each
line's `text`, `confidence` (0 to 1) and `box`, and the decoded `width` and
`height`. `--fast` uses Vision's fast recognition level, which skips language
correction; the default is the accurate level. `--lang` names the recognition
languages in order of preference, such as `en-US` or `de-DE,en-US`; a
language Vision does not offer at that level is a usage error (status 2) that
lists the ones it does. `-f` and `-l` are the short forms of `--fast` and
`--lang`. Interface version 2 of `ocr` prints plain text; version 1 printed
the JSON object without `--json`.

`barcode` prints each code's symbology and content as JSON. Boxes are
fractions of the image, measured from the top left. This lets a program read
a screenshot, for example one saved by `termios web snapshot`:

```sh
termios ocr screenshot.png
termios ocr --json --lang en-US scan.heic | jq -r '.lines[] | select(.confidence > 0.8) | .text'
curl -s https://example.com/sign.jpg | termios ocr -
```

Only JPEG, PNG, HEIC/HEIF, GIF and WebP files are opened, of at most 32 MiB
(stdin included) and 64 megapixels; an image of more than 50 megapixels is
decoded scaled down to about that size. Reading, decoding and recognition
take the programs' image turn described under `termios convert-image` (status
6 when too many are waiting).

## termios media

```sh
termios media play FILE
termios media pause | resume | stop | info
```

Plays an audio file from the guest (MP3, AAC and M4A, WAV, AIFF, CAF, FLAC
and the other formats AVFoundation reads; at most 256 MiB) in Termios, the
equivalent of `termux-media-player`. One file plays at a time: `play`
replaces whatever is playing, prints the `info` object and returns at once.
`pause` and `resume` hold and continue it, `stop` ends it, and `info` prints
`state` (`playing`, `paused` or `stopped`), and for a track also `file` (as
given to `play`), `position` and `duration` in seconds, and `paused_by`
(`command`, `background` or `interruption` while paused, otherwise null).
`pause`, `resume` and `stop` exit 1 when there is nothing to act on.

It uses the Speech permission (`say`), as `termios say` does, and the same
audio session: playback mixes with the keep-alive's silent audio, is refused
with status 6 while `termios record` or `termios listen` holds the
microphone, and plays even with the silent switch on. `play` and `resume`
need Termios in the foreground (status 3 otherwise).

When Termios goes to the background, playback pauses (`paused_by` is
`background`); `termios media resume` continues it once Termios is in front
again. A call, an alarm or Siri pauses it too (`interruption`). The player
never starts or extends the background keep-alive: Termios declares the
audio background mode for the keep-alive, and a player that kept playing
would keep the app running, so it holds the audio session only while it
plays. With the keep-alive on, the app keeps running in the background as the
keep-alive decides, and the track stays paused. A track that ends, and the
copy Termios played it from, are gone; `info` then reports `stopped`.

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
