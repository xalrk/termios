"""Checks the JSON printed by the Termux:API compatibility commands: it parses
and has Termux's field names, with null where iOS has no value. Also checks
that every command of Termux:API's script set has a row in
docs/TERMUX_COMPAT.md and, run without arguments, does what its status there
says.

usage: python3 -I check_json.py OUT
"""
import json
import os
import re
import sys

out = sys.argv[1] + "/json/"
problems = []


def load(name, lines=False):
    with open(out + name + ".out", encoding="utf-8") as f:
        text = f.read()
    try:
        return [json.loads(l) for l in text.splitlines() if l.strip()] if lines else json.loads(text)
    except ValueError as e:
        problems.append("%s: not JSON (%s): %r" % (name, e, text[:200]))
        return None


def keys(name, value, wanted):
    if not isinstance(value, dict):
        problems.append("%s: not an object" % name)
        return
    missing = [k for k in wanted if k not in value]
    if missing:
        problems.append("%s: missing %s" % (name, missing))


# Termux's fields, from termios camera --list in its order; what iOS does not
# give (focal lengths in mm, the sensor size) is null.
cameras = load("camera-info")
if cameras != [
        {"id": "0", "facing": "back", "jpeg_output_sizes": [{"width": 4032, "height": 3024}, {"width": 1920, "height": 1080}],
         "focal_lengths": None,
         "auto_exposure_modes": ["CONTROL_AE_MODE_OFF", "CONTROL_AE_MODE_ON", "CONTROL_AE_MODE_ON_AUTO_FLASH",
                                 "CONTROL_AE_MODE_ON_ALWAYS_FLASH"],
         "physical_size": None, "capabilities": ["backward_compatible", "manual_sensor"]},
        {"id": "1", "facing": "front", "jpeg_output_sizes": [{"width": 4032, "height": 3024}], "focal_lengths": None,
         "auto_exposure_modes": ["CONTROL_AE_MODE_ON"], "physical_size": None,
         "capabilities": ["backward_compatible", "depth_output"]},
        {"id": "2", "facing": "back", "jpeg_output_sizes": [], "focal_lengths": None,
         "auto_exposure_modes": ["CONTROL_AE_MODE_ON", "CONTROL_AE_MODE_ON_AUTO_FLASH", "CONTROL_AE_MODE_ON_ALWAYS_FLASH"],
         "physical_size": None, "capabilities": ["backward_compatible", "logical_multi_camera"]}]:
    problems.append("camera-info: %r" % cameras)

if load("contact-list") != [{"name": "Ada Example", "number": "+44 20 7946 0000"}, {"name": "Bob", "number": "555 0100"}]:
    problems.append("contact-list: %r" % load("contact-list"))

# Termux leaves out battery fields it has no value for; so does Termios.
battery = load("battery-status")
if battery != {"status": "CHARGING", "percentage": 85}:
    problems.append("battery-status: %r" % battery)

for name, wanted in [("dialog-confirm", {"code": -1, "text": "yes"}), ("dialog-text", {"code": -1, "text": "typed text"}),
                     ("dialog-radio", {"code": -1, "text": "b", "index": 1}),
                     ("dialog-date-format", {"code": -1, "text": "04/12/2026 Friday"}),
                     ("dialog-time", {"code": -1, "text": "07:05"}),
                     ("dialog-counter", {"code": -1, "text": "3"}),
                     ("dialog-counter-default", {"code": -1, "text": "50"}),
                     ("dialog-checkbox", {"code": -1, "text": "[a, c]",
                                          "values": [{"index": 0, "text": "a"}, {"index": 2, "text": "c"}]}),
                     ("dialog-checkbox-none", {"code": -1, "text": "[]"})]:
    value = load(name)
    if value != wanted:
        problems.append("%s: %r, expected %r" % (name, value, wanted))

date = load("dialog-date")
if not (isinstance(date, dict) and date.get("code") == -1 and date.get("text", "").startswith("Fri Dec 04 00:00:00 ")
        and date["text"].endswith(" 2026")):
    problems.append("dialog-date in Java's Date.toString() form: %r" % date)

with open(out + "dialog-list.out", encoding="utf-8") as f:
    if not f.read().startswith("confirm - "):
        problems.append("dialog -l lists the widgets as Termux does")

if load("dialog-speech") != {"code": -1, "text": 'hello "world"'}:
    problems.append("dialog speech: %r" % load("dialog-speech"))
with open(out + "speech-to-text.out", encoding="utf-8") as f:
    lines = f.read().splitlines()
    if lines != ["hello", 'hello "wor', 'hello "world"']:
        problems.append("speech-to-text: the partial results, then the final text: %r" % lines)

engines = load("tts-engines")
if not (isinstance(engines, list) and engines and set(engines[0]) == {"name", "label", "default"}):
    problems.append("tts-engines: %r" % engines)

location = load("location")
keys("location", location, ["latitude", "longitude", "altitude", "accuracy", "vertical_accuracy", "bearing",
                            "speed", "elapsedMs", "provider"])
if location != {"latitude": 51.5, "longitude": -0.12, "altitude": 35.5, "accuracy": 8, "vertical_accuracy": 4,
                "bearing": None, "speed": 0, "elapsedMs": 1250, "provider": None}:
    problems.append("location values: %r" % location)
if load("location-last") != location:
    problems.append("location -r last: %r" % load("location-last"))
updates = load("location-updates", lines=True)
if not updates or len(updates) != 2 or updates[0] != location:
    problems.append("location -r updates: one object per line: %r" % updates)

sensors = load("sensor-list")
keys("sensor-list", sensors, ["sensors"])
readings = load("sensor", lines=True)
if readings:
    reading = readings[0]
    keys("sensor", reading, ["Accelerometer", "Gyroscope", "Proximity"])
    # Android's sign: lying flat, +9.81 on z; iOS's gravity there is -1 g.
    values = reading.get("Accelerometer", {}).get("values") or []
    if len(values) != 3 or any(abs(a - b) > 1e-3 for a, b in zip(values, [-4.903325, 9.80665, 0])):
        problems.append("sensor accelerometer in m/s^2: %r" % reading.get("Accelerometer"))
    if set(reading) != {"Accelerometer", "Gyroscope", "Proximity"}:
        problems.append("sensor: only the sensors asked for: %r" % sorted(reading))
readings = load("sensor-new", lines=True)
if readings:
    reading = readings[0]
    if set(reading) != {"Gravity", "Linear Acceleration", "Rotation Vector", "Step Counter"}:
        problems.append("sensor-new: %r" % sorted(reading))
    close = lambda got, want: len(got) == len(want) and all(abs(a - b) < 1e-6 for a, b in zip(got, want))
    if not close(reading.get("Gravity", {}).get("values", []), [0, 9.80665, 0]):
        problems.append("sensor Gravity: %r" % reading.get("Gravity"))
    if not close(reading.get("Linear Acceleration", {}).get("values", []), [-4.903325, 0, 0]):
        problems.append("sensor Linear Acceleration: %r" % reading.get("Linear Acceleration"))
    # iOS's identity attitude (x to magnetic north) is a quarter turn about
    # z from Android's (y to north): x, y, z, w.
    half = 0.5 ** 0.5
    if not close(reading.get("Rotation Vector", {}).get("values", []), [0, 0, half, half]):
        problems.append("sensor Rotation Vector: %r" % reading.get("Rotation Vector"))
    if reading.get("Step Counter") != {"values": [4200]}:
        problems.append("sensor Step Counter: %r" % reading.get("Step Counter"))
shortest = load("sensor-shortest", lines=True)
if shortest and set(shortest[0]) != {"Accelerometer"}:
    problems.append("sensor -s acc: the shortest name that contains it: %r" % sorted(shortest[0]))
everything = load("sensor-all", lines=True)
if everything and set(everything[0]) != {"Accelerometer", "Gyroscope", "Gravity", "Linear Acceleration",
                                         "Rotation Vector", "Step Counter", "Proximity"}:
    problems.append("sensor -a: %r" % sorted(everything[0]))

# termios audio: 48 kHz to headphones at half volume.
audio = load("audio-info")
if audio != {"PROPERTY_OUTPUT_SAMPLE_RATE": "48000", "PROPERTY_OUTPUT_FRAMES_PER_BUFFER": None,
             "AUDIOTRACK_SAMPLE_RATE": 48000, "AUDIOTRACK_BUFFER_SIZE_IN_FRAMES": None,
             "BLUETOOTH_A2DP_IS_ON": False, "WIREDHEADSET_IS_CONNECTED": True}:
    problems.append("audio-info: %r" % audio)
volume = load("volume")
if volume != [{"stream": "music", "volume": 50, "max_volume": 100}]:
    problems.append("volume: %r" % volume)

# termux-saf-*: Termux's entries (name, type, uri, last_modified, length for
# files) for paths under the mounted folder; a link leading outside it is
# left out of the listing.
FOLDER = "vnd.android.document/directory"
dirs = load("saf-dirs")
if not (isinstance(dirs, list) and len(dirs) == 1 and dirs[0].get("name") == "Docs"
        and dirs[0].get("type") == FOLDER and dirs[0].get("uri", "").endswith("/mnt/Docs")):
    problems.append("saf-dirs: the one mounted folder: %r" % dirs)
listing = load("saf-ls")
if isinstance(listing, list):
    names = {e.get("name"): e for e in listing}
    if set(names) != {"link.txt", "note.txt", "sub"}:
        problems.append("saf-ls: %r" % sorted(names))
    for entry in listing:
        keys("saf-ls " + str(entry.get("name")), entry, ["name", "type", "uri", "last_modified"])
    if names.get("sub", {}).get("type") != FOLDER or "length" in names.get("sub", {}):
        problems.append("saf-ls: a folder: %r" % names.get("sub"))
note = load("saf-stat")
if not (isinstance(note, dict) and note.get("name") == "note.txt" and note.get("type") == "text/plain"
        and note.get("length") == 5 and note.get("uri", "").endswith("/mnt/Docs/note.txt")):
    problems.append("saf-stat: %r" % note)
# A name with control characters reads back as the same name.
odd = load("saf-ls-control")
if not (isinstance(odd, list) and len(odd) == 1 and odd[0].get("name") == "a\x1b[31mb\x01c"
        and odd[0].get("uri", "").endswith("/mnt/Docs/odd/a\x1b[31mb\x01c")):
    problems.append("saf-ls-control: %r" % odd)

fingerprint = load("fingerprint")
keys("fingerprint", fingerprint, ["errors", "failed_attempts", "auth_result"])
if fingerprint and fingerprint["auth_result"] != "AUTH_RESULT_SUCCESS":
    problems.append("fingerprint: %r" % fingerprint)

# Every command of Termux:API's script set, run without arguments (run.sh):
# one that is not possible or not provided prints one line on stderr that
# says which and exits 1; any other exits 0, or exits 1 with its usage line
# when it needs arguments.
HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "termux-api-scripts.txt"), encoding="utf-8") as f:
    commands = [line.split()[0] for line in f if line.strip() and not line.startswith("#")]
if len(commands) != 57 or len(set(commands)) != 57:
    problems.append("termux-api-scripts.txt: %d names, Termux:API has 57" % len(commands))
statuses = {}
with open(os.path.join(HERE, "..", "..", "docs", "TERMUX_COMPAT.md"), encoding="utf-8") as f:
    page = f.read()
table = page[page.index("## Commands"):page.index("From Termux's own tools:")]
for row in table.splitlines():
    cells = row.split("|")
    if len(cells) < 4:
        continue
    for command in re.findall(r"`(termux-[a-z0-9-]+)`", cells[1]):
        if command in statuses:
            problems.append("docs/TERMUX_COMPAT.md: two rows for %s" % command)
        statuses[command] = cells[2].strip()
REFUSALS = {"Not possible": "not possible on iOS: ", "Not provided": "not provided in Termios: "}
for command in commands:
    if command not in statuses:
        problems.append("docs/TERMUX_COMPAT.md: no row for %s" % command)
        continue
    try:
        with open(os.path.join(sys.argv[1], "all", command + ".status")) as f:
            code = int(f.read())
        with open(os.path.join(sys.argv[1], "all", command + ".err"), encoding="utf-8") as f:
            err = f.read().splitlines()
    except (OSError, ValueError):
        problems.append("%s: not run" % command)
        continue
    status = statuses[command]
    if status in REFUSALS:
        if code != 1 or len(err) != 1 or not err[0].startswith("%s: %s" % (command, REFUSALS[status])):
            problems.append("%s (%s): status %d, stderr %r" % (command, status, code, err[:3]))
    elif status in ("Works", "Partial"):
        if not (code == 0 or (code == 1 and err and err[0].startswith("usage: " + command))):
            problems.append("%s (%s): status %d, stderr %r" % (command, status, code, err[:3]))
    else:
        problems.append("docs/TERMUX_COMPAT.md: %s has the status %r" % (command, status))

if problems:
    print("\n".join("FAIL " + p for p in problems))
    sys.exit(1)
print("JSON OK")
