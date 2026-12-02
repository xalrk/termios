# Graphical programs (X11 through VNC)

`tools/guest/termios-gui` starts a virtual-framebuffer X server with a VNC
endpoint on 127.0.0.1 inside the Alpine guest and serves the noVNC viewer
through websockify, so X programs can be shown in the app's web preview
(`termios preview URL`).

## Commands

| Command | Effect |
|---|---|
| `termios gui install` | `apk add tigervnc novnc websockify xterm xclip xauth xdpyinfo font-misc-misc font-cursor-misc`. |
| `termios gui start [--size WxH] [--depth 16\|24] [--dpi N] [--backend xvnc\|xvfb] [--display :N] [--web-port P] [--no-web] [--no-password]` | Start TigerVNC's `Xvnc` (default) or `Xvfb` with `x11vnc`, plus websockify on port 6080. A random eight-character VNC password is set by default, because other apps on the phone can reach loopback ports. |
| `termios gui run [--] CMD` | Start an X program on the display, detached. |
| `termios gui url` / `open` | Print the viewer address (`vnc.html?autoconnect=1&resize=scale&password=...`) or show it with `termios preview`. |
| `termios gui paste` / `copy` / `clip-watch` | Copy `/dev/clipboard` into the X clipboard, the X clipboard into `/dev/clipboard`, or watch the X clipboard. App-to-X copying is on demand only: reading the iOS pasteboard in a loop would trigger the system paste prompt. |
| `termios gui status` / `stop` / `env` | |

Defaults: 1024x768, depth 24, 96 dpi. noVNC's `resize=scale` fits the screen
to the preview; on a phone in portrait the text is small, so `--size 800x600`
or `--dpi 120` with a larger size are the practical settings. noVNC sends X
keysyms, which `Xvnc` maps to keycodes itself, so the iOS keyboard layout
applies; noVNC's on-screen keyboard button opens the iOS keyboard.

## Results on Linux CI

Package installs in the guest are fast: the X servers, VNC servers and
clients (119 packages) took 48 s, noVNC with websockify 20 s, Wayland
compositors 37 s, Tk, GTK and Mesa 32 s.

Results from run 46805779602 (the first runs were 46580506355 and 46592621338):

| Item | Result |
|---|---|
| `Xvnc` and `Xvfb` start | Works: the VNC extension listens and xkbcomp runs. |
| X clients (`xterm`, `xclock`, `xeyes`) on `Xvnc` or `Xvfb` with `x11vnc` | Works: windows map within 6 s and the VNC frame shows them. They hung in the first runs, on the abstract socket `@/tmp/.X11-unix/XN`. |
| `termios gui start`, `run`, `url`, `paste`, `copy`, `stop` | Works. |
| Tk (`wish`) | Works. |
| GTK 3 (`zenity`) | Fails: no window after 120 s. |
| Mesa software rendering (`glxinfo`, `glxgears`) | Fails: `MESA: error: Failed to create anonymous file for memory allocations` (memfd). |
| noVNC in headless Chromium | Fails: the page loads but the canvas is never painted. |
| weston headless | Fails: `Could not draw a surface, most likely due to insufficient disk space` (memfd `ftruncate` returns `EINVAL`). |
| sway or cage headless (pixman) + wayvnc | Compositors start and wayvnc serves VNC, but frames are blank: `failed to set size of SHM backing memory file: Invalid argument` (same memfd bug); wayvnc also calls `get_mempolicy` (stub). |
| Kernel probes for display servers | `SO_PEERCRED` and abstract-socket connect-and-accept work; memfd sizing, memfd passed with `SCM_RIGHTS` then mapped (`wl_shm`, the emulator crashes) and `shmat` after `IPC_RMID` (MIT-SHM) fail. |

On `Xvnc` the screen updates about once a second while idle, at about 1 % of
one core; frames are uploaded as PNG artifacts of the workflow.

## What the kernel needs for graphics

1. A working connect/accept path for abstract Unix sockets (X11 clients use
   them first).
2. `ftruncate` and `fallocate` on a memfd, and `MAP_SHARED` mappings of a
   memfd that are shared across processes, including one received with
   `SCM_RIGHTS` (all Wayland clients, foot, wayvnc, Mesa's shared buffers).
3. Linux semantics for `shmat` after `IPC_RMID` (MIT-SHM in x11vnc and X
   clients).

## Audio and MIDI

Audio is out of scope for this tool. A PulseAudio- or PipeWire-compatible
sink that reaches the app needs a device the app reads: a `/dev/termios/pcm-out`
character device fed by the app's AVAudioEngine, on the pattern of
`/dev/clipboard`. PulseAudio's `module-pipe-sink` (or PipeWire's pipe-tunnel
module) writes raw PCM in a fixed format to such a file, so no guest audio
server changes are needed; ALSA programs can use the `file` PCM plugin. The app
would need the `audio` background mode to keep playing, a ring buffer sized
for about 100 ms of latency, and a format agreed up front (for example 48 kHz,
16-bit stereo). MIDI needs CoreMIDI on the app side and a raw-byte
`/dev/midi` device in the guest; ALSA sequencer programs will not work without
a sequencer implementation in the kernel.
