# Photos, camera, contacts, scanning and audio

Part of the [guest commands](../GUEST_COMMANDS.md), where the shared conventions,
exit statuses, and cancellation rules are described.

## termios pick

```sh
termios pick [-v | -a] [-n COUNT] [-T SECONDS] [--jpeg | --png] [--max-edge PIXELS]
             [--strip-location] DIRECTORY
```

Shows the system photo picker and copies the photos (videos with `-v`, either
with `-a`) the user picks, up to `COUNT` (default 1, at most 50), into
`DIRECTORY` in the guest, without overwriting existing files. The picker runs
outside Termios and gives the app only what the user picks, so no photo
library permission is involved. The command prints
`{"files": [...], "failed": N}` with the guest paths and the number of picked
items that could not be copied, and exits 1 when the picker is cancelled or
none of the picked items could be copied. Without the options below, picked
photos arrive exactly as stored, usually HEIC, with all their metadata,
including the location where they were taken.

| Option | Effect on each picked still image (videos are never changed) |
|---|---|
| `--jpeg`, `--png` | Converts it to JPEG (quality 0.85) or PNG, keeping the original name with the new extension. |
| `--max-edge PIXELS` | Scales it down so the longer edge is at most `PIXELS` (16 to 16384); smaller images keep their size. |
| `--strip-location` | Removes the location and other identifying metadata (below). |

A converted or scaled image is written upright (the orientation is applied to
the pixels) and keeps only its capture time and camera settings: no location
unless it was asked for, no maker notes, comments, serial numbers, or
embedded thumbnails. Transparent parts become white in a JPEG. Images of
more than 64 megapixels are not decoded, and an image written is at most 50
megapixels.

`--strip-location` alone never re-encodes. It copies the file with the same
pixels and metadata, less the GPS position (in EXIF and XMP), the IPTC and
XMP place names (city, state, country, sub-location, and the IPTC Extension
location structures), camera and lens serial numbers, and the camera owner's
name, then reads the copy back to check. A maker's own notes (Apple's
MakerNote, for example) usually stay; they hold no GPS position. Images with
several frames are copied the same way.

When ImageIO, Apple's image framework, cannot copy a format that way, the file
arrives unchanged instead. This was tested with macOS's ImageIO, which iOS
shares (`tests/guest-commands/image.m`). JPEG and HEIC lose all of these
details without re-encoding. PNG keeps its GPS and TIFF its serial numbers, so
those files arrive unchanged. Formats ImageIO cannot write (WebP, camera RAW
such as ProRAW DNG) always arrive unchanged.

Images ImageIO cannot read, images too large to decode, and files the
location could not be removed from arrive unchanged; with any of these
options the output lists them in `"unconverted": [{"name": ..., "reason":
...}]`. For programs that cannot open HEIC, or that send images elsewhere,
`--jpeg --max-edge 2048 --strip-location` is a good combination; large images
are also slow to process under the interpreter.

Without options `termios pick` still copies the original files, so scripts that
rely on them are not affected.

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

Before a movie's copy is used, it is read back to check the file's and each
track's metadata in every format AVFoundation reads. Movies are never
converted to JPEG.

A file whose location cannot be removed is imported unchanged, and the notice
that reports the import says so. This happens with:

- a format that cannot be copied without re-encoding;
- a movie AVFoundation cannot export or whose copy still names a place;
- a folder or bundle, which is never changed;
- any file while another of the user's own image jobs is still running after
  five seconds.

## termios convert-image

```sh
termios convert-image [--jpeg | --png] [--max-edge PIXELS] [--strip-location] INPUT OUTPUT
```

Converts an image file already in the guest, natively and at full speed, with
the same options and rules as `termios pick`. Without `--jpeg` or `--png`,
an `OUTPUT` ending in `.jpg`, `.jpeg`, or `.png` names the format, and other
names keep the input's format; an option that disagrees with the extension
is a usage error. `INPUT` and `OUTPUT` may be the same file: the new file is
written beside `OUTPUT` and renamed over it, so a failed write leaves
`OUTPUT` as it was. A symlink `OUTPUT` is written through in place, as `cp`
does, and so is a file in a directory where nothing new may be created.

The image is decoded inside the app, so only JPEG, PNG, HEIC/HEIF, GIF, and
WebP files are opened, checked by their first bytes and by ImageIO's reading
of the type before anything is decoded. Files are read up to 32 MiB, and
images of more than 64 megapixels are refused.

Image work that programs ask for (`convert-image`, `ocr`, `barcode`, and the
clipboard's images) runs one job at a time. Each job holds its turn from
before it reads its input until it has written its output, so the memory this
work takes is bounded whatever programs do. At most four more jobs wait in
line, first come, first served; further ones are refused at once with status
6. The user's own image work (shared and dropped files, `termios pick`) has a
turn of its own and never waits behind programs.

`convert-image` needs the `vision` capability, like `ocr` and `barcode`, so
turning Image recognition off in Settings > Permissions, or safe mode, stops
it. The command exits 1 when the image cannot be read, converted, or written,
2 for a usage error, 5 when denied, and 6 when too many image jobs are
waiting.

```sh
termios convert-image IMG_0001.HEIC IMG_0001.jpg
termios convert-image --max-edge 1600 --strip-location photo.jpg small.jpg
```

## termios camera

```sh
termios camera [-c] [-f] [-T SECONDS] [FILE.jpg | FILE.png]
termios camera --capture [-f | --device ID] [-T SECONDS] FILE
termios camera --list
```

Takes a photo with the camera and saves it to `FILE` as JPEG, or PNG when the
name ends in `.png`. With `-c` it also reads barcodes and QR codes in the
photo and reports them; a file is then optional. `-f` (`--front`) opens the
front camera instead of the back one (the user can still switch in the view);
without a front camera the command exits 1. The command prints the file, its
size, the image dimensions, and, with `-c`, the `codes` found. PNG photos are
stored upright (PNG has no orientation flag; JPEG keeps it).

The first use asks for camera access; with access refused, the command exits 1
instead of showing a black camera view. A `FILE` in a directory that does not
exist is refused before the camera opens.

`termios camera --list` prints the cameras as
`{"cameras":[{"id":...,"position":"back","type":"wide-angle","name":"Back Camera",...},...]}`
without opening the camera or asking for camera access. The back wide-angle
camera comes first and the front one second, then the others in the order iOS
gives them. Each camera has:

- `id`, the device's unique identifier;
- `position`: `back`, `front`, or `unspecified`;
- `type`: `wide-angle`, `ultra-wide`, `telephoto`, `dual`, `dual-wide`,
  `triple`, or `true-depth` (the combined `dual` and `triple` devices switch
  lenses by themselves);
- `photo_sizes`, the photo sizes its formats offer, each once, largest first,
  as `{"width":W,"height":H}`;
- `exposure_modes`, of `locked`, `auto`, `continuous`, and `custom`, the last
  one manual exposure;
- `flash`, `virtual` (a device made of several cameras), `depth` (gives depth
  data), `aperture` (the f-number), and `field_of_view` (of its current
  format, in degrees).

iOS reports no focal length in millimetres and no sensor size. The camera view
itself offers only the back and the front camera.

`termios camera --capture FILE` takes a photo with no camera view and no
shutter to press. It uses the back wide-angle camera, the front one (`-f`), or
the camera whose `id` `--device` gives. The camera settles its exposure and
focus for up to 2 seconds, then the photo is written to `FILE` as JPEG,
whatever the name, with any location removed. The command prints `file`,
`bytes`, `width`, `height`, and `camera` (the id).

Capturing needs the `camera.capture` permission, which is off by default (Off,
Session, or Always; raising it needs Face ID, Touch ID, or the passcode; safe
mode turns it off), and Termios in front (exit 3 otherwise). Termios's own
prompt comes first and iOS's camera access request after it, so a refused or
turned-off permission (exit 5) never reaches iOS; a usage error is exit 2
whatever the permission.

While the camera is on, a banner at the top of Termios names the program
(`NAME (pid N), started by PARENT (pid M)`) with a Stop button. Once the photo
is taken, the phone gives a short haptic tap besides the shutter sound iOS
plays unless the phone is silenced. Tapping Stop ends the command with exit 1.
If Termios leaves the front the exit status is 3, and if the permission ends
(turned off, or a session grant ending) it is 5. No photo is written in any of
these cases, even when the shutter had already sounded.

Three photos may follow one another, then one every 5 seconds; a photo
asked for sooner exits 7 and names the wait.

## termios contacts

```sh
termios contacts [-m] [-T SECONDS]
termios contacts --all
```

Shows the system contact picker and prints the contact the user picks (several
with `-m`) as JSON: names, organisation, phone numbers, and email addresses. The
picker runs outside Termios, so no contacts permission is involved and only
the chosen contacts are returned.

`termios contacts --all` prints every contact that has a phone number, as
`{"contacts":[{"name":"...","number":"..."},...]}`: the full name (or the
organisation) and the first phone number, sorted by name as the Contacts app
sorts. Names and numbers come without control characters and have at most 200
characters each; at most 50,000 contacts are read.

Reading them all needs the `contacts.list` permission, which is off by default
(Off, Session, or Always; raising it needs Face ID, Touch ID, or the passcode;
safe mode turns it off). Its Settings page warns that at Always every Linux
program can read all contacts. The command also needs iOS's contacts access,
asked only after Termios's own prompt, and Termios in front (exit 3
otherwise). When the permission is refused, the command exits 5 before iOS is
asked. Three reads may follow one another, then one a minute; a read asked for
sooner exits 7 and names the wait.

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
line's `text`, `confidence` (0 to 1), and `box`, and the decoded `width` and
`height`.

Recognition uses Vision, Apple's image recognition framework. `--fast` uses
Vision's fast recognition level, which skips language correction; the default
is the accurate level. `--lang` names the recognition languages in order of
preference, such as `en-US` or `de-DE,en-US`; a language Vision does not offer
at that level is a usage error (status 2) that lists the ones it does. `-f`
and `-l` are the short forms of `--fast` and `--lang`. Interface version 2 of
`ocr` prints plain text; version 1 printed the JSON object without `--json`.

`barcode` prints each code's symbology (the kind of code) and content as JSON.
Boxes are fractions of the image, measured from the top left. With these
commands a program can read a screenshot, for example one saved by
`termios web snapshot`:

```sh
termios ocr screenshot.png
termios ocr --json --lang en-US scan.heic | jq -r '.lines[] | select(.confidence > 0.8) | .text'
curl -s https://example.com/sign.jpg | termios ocr -
```

Only JPEG, PNG, HEIC/HEIF, GIF, and WebP files are opened, of at most 32 MiB
(stdin included) and 64 megapixels; an image of more than 50 megapixels is
decoded scaled down to about that size. Reading, decoding, and recognition
take the programs' image turn described under `termios convert-image` (status
6 when too many are waiting).

## termios media

```sh
termios media play FILE
termios media pause | resume | stop | info
```

Plays an audio file from the guest (MP3, AAC and M4A, WAV, AIFF, CAF, FLAC,
and the other formats AVFoundation reads; at most 256 MiB) in Termios, the
equivalent of `termux-media-player`. One file plays at a time: `play`
replaces whatever is playing, prints the `info` object, and returns at once.
`pause` and `resume` hold and continue the track, and `stop` ends it. `info`
prints `state` (`playing`, `paused`, or `stopped`), and for a track also
`file` (as given to `play`), `position` and `duration` in seconds, and
`paused_by` (`command`, `background`, or `interruption` while paused,
otherwise null). `pause`, `resume`, and `stop` exit 1 when there is nothing to
act on.

It uses the Speech permission (`say`), as `termios say` does, and the same
audio session: playback mixes with the keep-alive's silent audio, is refused
with status 6 while `termios record` or `termios listen` holds the
microphone, and plays even with the silent switch on. `play` and `resume`
need Termios in the foreground (status 3 otherwise).

When Termios goes to the background, playback pauses (`paused_by` is
`background`); `termios media resume` continues it once Termios is in front
again. A call, an alarm, or Siri pauses it too (`interruption`). When a track
ends, it is gone, along with the copy Termios played it from; `info` then
reports `stopped`.

The player never starts or extends the background keep-alive. Termios declares
the audio background mode for the keep-alive, and a player that kept playing
would keep the app running, so the player holds the audio session only while
it plays. With the keep-alive on, the app keeps running in the background as
the keep-alive decides, and the track stays paused.

## termios midi

```sh
termios midi list [--json]
termios midi monitor [--json] [SOURCE]
termios midi send DESTINATION HEX...
termios midi send DESTINATION --note N [--velocity V] [--channel C] [--ms D]
```

Reaches MIDI 1.0 instruments connected to the phone (USB, or a Bluetooth
instrument already connected in another app) through CoreMIDI, which needs no
entitlement and shows no iOS prompt. Each use asks for the `midi`
permission first, every time by default, because the instruments are outside
the guest; the permission can be set to once per session, always, or off in
Settings, Permissions.

`list` prints a line for each source (an instrument that sends) and
destination (one that receives): its index, name, maker, and `[offline]` when
it is gone for now. `--json` prints `sources` and `destinations`, each entry
with `index`, `name`, `manufacturer`, `model`, `id` (CoreMIDI's unique id),
`offline`, and `termios_loopback`. With no instrument connected, `list` prints
nothing (`--json`: two empty lists), says so on stderr, exits 0, and asks
nothing.

`monitor` prints each message one source sends, or every source when none is
named, one per line. It runs until it is interrupted (Ctrl-C or another
signal), or until the reader of its output is gone (for example after
`| head -n 1`; then it exits 141, as a program ended by SIGPIPE does).

The monitor also ends, with exit status 5, as soon as the permission no longer
allows it. A monitor allowed without asking (`midi` at **Always**, or allowed
for now) ends once that no longer holds; a grant for now ends when Termios
goes to the background, or when 15 minutes pass without use. One that was
allowed once at the prompt ends once `midi` is turned off or safe mode is on.

A line is the source's index, a tab, the bytes in hex, and a description:

```text
0	90 3c 64  note-on channel=1 note=60 velocity=100
0	b0 07 7f  control-change channel=1 controller=7 value=127
0	f8  clock
```

`--json` prints one object per line instead, with `source`, `name`, `time`
(seconds since the monitor started), `bytes`, `type`, and the values of that
type: `channel` (1 to 16), `note`, `velocity`, `pressure`, `controller`,
`program`, `value` (pitch bend from -8192 to 8191), or `length` (System
Exclusive). Running status (messages that leave out a repeated status byte) is
followed, real-time messages are reported where they arrive, and a System
Exclusive message longer than 4096 bytes is printed in parts marked `partial`.
Messages wait for a slow reader up to 10,000 lines; beyond that new ones are
dropped and counted on stderr. Sources connected after the monitor started
need a new monitor.

`send` sends raw bytes, given as hex (`90 3c 64`, `903c64`, or `0x90`, at
most 32,768 bytes), which must be complete MIDI messages: each starts with a
status byte (no running status) and has all of its data bytes, and a System
Exclusive ends with `f7`. Anything else is a usage error (status 2) before
anything is sent. `--note` plays one note instead: note on with `--velocity`
(default 100) on `--channel` (1 to 16, default 1), then note off after
`--ms` milliseconds (default 500, at most 10,000), or at once when the
command is interrupted, so no note is left sounding. `SOURCE` and
`DESTINATION` are an index or a name (any case) from `list`.

iOS can restart its MIDI server, which leaves the app's MIDI connection
unusable. When `send` or a new `monitor` meets one of the errors that mean
this, Termios makes its connection again, once per command, and finds the
instrument again by the same index or name. It then sends the rest, or opens
the monitor. A monitor already running stops receiving and needs to be started
again.

The first MIDI command after Termios starts waits while iOS starts its
MIDI server, which can take many seconds; with no answer in 30 seconds it
says that CoreMIDI is still starting and exits 4, and the next command can
try again.

```sh
termios midi list
termios midi send 0 --note 60 --velocity 80 --ms 250
termios midi send "Launchkey Mini" b0 07 64
termios midi monitor --json | jq -r 'select(.type == "note-on") | .note'
```

`termios midi` does not provide pairing for Bluetooth LE MIDI instruments (pair
them in an app that offers it, such as GarageBand; once connected they are
listed here), MIDI network sessions, MIDI 2.0 messages, or virtual endpoints
for other apps.

The self-test (a launch with `--termios-self-test`, as the simulator workflow
makes) can create one loopback pair, "Termios Loopback", with
`termios midi loopback`: what is sent to its destination arrives from its
source, and using only it asks nothing. The loopback is compiled only into
the builds that contain the self-test (the simulator, and device builds that
define `TERMIOS_DEVICE_SELF_TEST`); in any other build or launch that action
exits 5.

## termios record, termios listen, termios voices

```sh
termios record [-d SECONDS] [--banner] [--bitrate KBPS] [--rate HZ] [--channels N] FILE.m4a | FILE.wav
termios record --status | --stop
termios listen [-d SECONDS] [-l LANGUAGE] [-o | -n] [--partial] [AUDIO-FILE]
termios voices [-l LANGUAGE]
```

`record` records from the microphone for `SECONDS` (default 10, at most 600)
into an AAC (`.m4a`) or PCM (`.wav`) file, and prints `file`, `seconds` (the
length actually recorded), `requested_seconds`, `stopped` (Stop was tapped),
`interrupted` (the recording ended early on its own, for example because of a
call or a move to the background), and `bytes`. `--bitrate` sets the AAC bit
rate (16 to 320 kbit/s; not for `.wav`), `--rate` the sample rate (8000 to
48000 Hz, default 44100), and `--channels` 1 (the default) or 2; settings the
microphone cannot record with end in exit 1.

Recording needs the `record` permission (Ask by default), which `record` asks
for once its arguments are read, so a usage error is exit 2 whatever the
permission. `listen` needs the same permission for the microphone.

With `--banner`, a banner at the top of Termios names the program with a Stop
button instead of the alert below, so the terminal stays usable while the
recording runs (in the background of the shell, for example). When Termios
leaves the front, such a recording ends: the command keeps what was recorded,
prints the result as usual, and exits 3. When the permission no longer allows
the recording, it also ends, but the recording is discarded and the exit
status is 5.

`termios record --status` prints `{"recording":false}`, or `recording`,
`file`, `seconds` (so far), `limit`, and `banner` while a recording runs.
`termios record --stop` ends the recording as Stop does, waits up to 5 seconds
for the file, and prints `stopped` and `file`. Neither needs a permission.

Whatever ends a recording (its limit, Stop,
`--stop`, the command being killed, the app leaving the front), the
microphone is released, and iOS's recording indicator goes out, before
anything is written for the caller.

`listen` transcribes speech from the microphone for up to `SECONDS` (default
10, at most 60), or from an audio file in the guest of at most 256 MiB, and
prints the text, its timed segments, `on_device`, and `language`. Recognition
runs on the device whenever the language supports that, so no audio leaves
the phone; for a language that does not, the command fails unless `-n` allows
sending the audio to Apple's servers. `-o` insists on the device (the
default, stated explicitly). With `--partial`, each partial transcription is
printed as it arrives, as one line `{"partial":true,"text":"..."}` (the whole
text so far; the same text is not repeated), and the final object, which has
no `partial` field, follows as before:

```sh
termios listen --partial -d 20 | while read -r line; do echo "$line" | jq -r .text; done
```

While the microphone is open, both commands (`record` without `--banner`)
show an alert titled "A Linux program is recording" with a Stop button, which
ends the recording early and keeps what was recorded. Because of that alert,
both take part in the one-at-a-time rule for sheets and alerts (exit 6 while
another is shown). Only one command uses audio at a time: `record`, `listen`
from the microphone, and `say` exit 6 while another of them holds the audio
session (several `say` commands still queue their speech).

`voices` lists the voices `termios say -l` can use. The first use of the
microphone and of speech recognition each ask for permission. Recording and
listening need Termios in the foreground (exit 3 otherwise). Once permission is granted, iOS shows its
own recording indicator but asks nothing further; the alert above is
Termios's own sign.
