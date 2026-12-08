"""Stand-in for the Termios guest commands, used by the tests.

Every script in fake-bin runs main(). `termios SUBCOMMAND ...` behaves as
`termios-SUBCOMMAND ...`. A command appends its name (always the hyphenated
one), argv, stdin, the contents of any -f input file and how it was invoked
("termios" or "hyphenated") to the JSON-lines file named by TERMIOS_FAKE_LOG,
then behaves as told by the JSON object in the file named by
TERMIOS_FAKE_CONTROL, keyed by hyphenated command name:

  exit     exit status (default 0)
  stdout   text to print instead of the default output
  stderr   text to print on stderr
  sleep    seconds to sleep before answering
  job_id   termios-keepalive job begin: the job id to print (default 7)
  answer   termios-dialog: the text or option to print; termios-notify
           --ask --json: the answer object to print (default: the first
           --option)
  usage    the usage to print for -h (default: a generic line, as a Termios
           without the options probed for)
  png      termios-preview: write a PNG for -s (default true)
  bad_png  termios-preview: write a file that is not a PNG for -s
  on_term  log SIGTERM and exit 143, as Termios commands do
  old_usage  termios-share, termios-open-in: print the usage of app versions
           without -T

and under the key "termios":

  subcommands  the subcommands `termios help` lists (default: all fakes)
  version      what `termios version` prints
  exit         exit status of `termios help` and `termios version`

Usage requests (-h), `termios help`, `termios version` and
termios-permissions, which the server reads on its own, are not logged.
"""

import json
import os
import signal
import struct
import sys
import time
import zlib


def tiny_png():
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)
    pixels = zlib.compress(b"\x00\xff\x80\x00")
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", pixels) + chunk(b"IEND", b"")


INFO = {
    "model": "iPhone15,2", "system_name": "iOS", "system_version": "26.1", "app_version": "1.0",
    "app_build": "100", "physical_memory": 6442450944, "available_memory": 2147483648,
    "processor_count": 6, "active_processor_count": 6, "thermal_state": "nominal",
    "low_power_mode": False, "battery_level": 0.5, "battery_state": "unplugged",
    "disk_free": 1000, "disk_total": 2000, "disk_available_for_important_usage": 1500, "keepalive": False,
}

KEEPALIVE = ("keep-alive: %s\nlocation permission: when in use\nbackground activity session: not held\n"
             "latest location update: none\n")


def option(argv, flag):
    for index, value in enumerate(argv[:-1]):
        if value == flag:
            return argv[index + 1]
    return None


SUBCOMMANDS = ["info", "open", "notify", "keepalive", "share", "open-in", "dialog", "say", "haptic", "shortcut",
               "preview", "install-ipa", "permissions"]

PERMISSIONS = {"capabilities": {name: "ask" for name in (
    "notify", "open", "clipboard", "info", "dialog", "share", "open-in", "say", "haptic", "shortcut", "preview",
    "keepalive")}}

USAGE = {
    "termios-share": ("usage: %s [-t TITLE] [-T SECONDS] [FILE...]\n", "usage: %s [-t TITLE] [FILE...]\n"),
    "termios-open-in": ("usage: %s [-T SECONDS] FILE\n", "usage: %s FILE\n"),
}


def default_output(name, argv, spec):
    if name == "termios-permissions":
        return json.dumps(PERMISSIONS) + "\n"
    if name == "termios-info":
        return json.dumps(INFO) + "\n"
    if name == "termios-keepalive" and argv[:2] == ["job", "begin"]:
        return "%s\n" % spec.get("job_id", 7)
    if name == "termios-keepalive" and argv[:2] == ["job", "end"]:
        return ""
    if name == "termios-keepalive":
        return KEEPALIVE % ("on" if argv[:1] == ["on"] else "off")
    if name == "termios-shortcut":
        return "shortcut output\n"
    if name == "termios-dialog":
        if argv[:1] == ["choose"]:
            options = argv[argv.index("--") + 2:]
            return "%s\n" % spec.get("answer", options[0])
        if argv[:1] == ["input"]:
            return "%s\n" % spec.get("answer", "typed text")
        return ""
    if name == "termios-notify" and "--ask" in argv and "--json" in argv:
        answer = spec.get("answer", {"kind": "option", "value": option(argv, "--option")})
        return json.dumps(answer) + "\n"
    if name == "termios-preview":
        url = argv[0]
        lines = []
        if "-c" in argv:
            lines.append(json.dumps({"console": "log", "message": "hello from the page"}))
            lines.append(json.dumps({"console": "error", "message": "something failed"}))
        summary = {"url": url, "final_url": url, "title": "Fake page", "status": 200, "load_ms": 12, "error": None}
        if "-e" in argv:
            summary["result"] = spec.get("result", 42)
        if "-s" in argv:
            summary["snapshot"] = "/private/host/path/snapshot.png"
        lines.append(json.dumps(summary, sort_keys=True))
        return "\n".join(lines) + "\n"
    return ""


def main():
    name = os.path.basename(sys.argv[0])
    argv = sys.argv[1:]
    control_path = os.environ.get("TERMIOS_FAKE_CONTROL")
    control = {}
    if control_path and os.path.exists(control_path):
        with open(control_path, encoding="utf-8") as handle:
            control = json.load(handle)
    via = "hyphenated"
    if name == "termios":
        settings = control.get("termios", {})
        subcommands = settings.get("subcommands", SUBCOMMANDS)
        sub = argv[0] if argv else ""
        if sub in ("help", "-h", "--help"):
            sys.stdout.write("usage: termios SUBCOMMAND [ARGUMENTS]\n\n")
            for item in subcommands:
                sys.stdout.write("  %-12s %s\n" % (item, "does " + item))
            sys.stdout.write("  %-12s %s\n  %-12s %s\n\n" % ("version", "print the version", "help", "print this"))
            sys.exit(settings.get("exit", 0))
        if sub == "version":
            sys.stdout.write(settings.get("version", "Termios 1.2 (120)") + "\n")
            sys.exit(settings.get("exit", 0))
        if sub not in subcommands:
            sys.stderr.write("termios: unknown subcommand '%s'\n" % sub)
            sys.exit(2)
        name, argv, via = "termios-" + sub, argv[1:], "termios"
    spec = control.get(name, {})
    if argv[:1] == ["-h"]:
        usage = USAGE.get(name, ("usage: %s ...\n", "usage: %s ...\n"))[1 if spec.get("old_usage") else 0]
        sys.stdout.write(spec["usage"].replace("%s", name) if "usage" in spec else usage % name)
        sys.exit(0)

    stdin = sys.stdin.buffer.read().decode("utf-8", "replace") if not sys.stdin.isatty() else ""
    files = {}
    input_file = option(argv, "-f")
    if input_file is not None and os.path.exists(input_file):
        with open(input_file, encoding="utf-8") as handle:
            files[input_file] = handle.read()
    log_path = os.environ.get("TERMIOS_FAKE_LOG")

    def record(entry):
        if log_path:
            with open(log_path, "a", encoding="utf-8") as handle:
                handle.write(json.dumps(entry) + "\n")

    if name != "termios-permissions":
        record({"name": name, "argv": argv, "stdin": stdin, "files": files, "via": via})
    if spec.get("on_term"):
        def terminated(number, frame):
            record({"name": name + ":signal", "argv": [str(number)], "stdin": "", "files": {}})
            os._exit(128 + number)

        signal.signal(signal.SIGTERM, terminated)

    if name == "termios-preview":
        snapshot = option(argv, "-s")
        if snapshot is not None and spec.get("png", True):
            with open(snapshot, "wb") as handle:
                handle.write(b"not a png" if spec.get("bad_png") else tiny_png())

    if spec.get("sleep"):
        time.sleep(spec["sleep"])
    sys.stdout.write(spec["stdout"] if "stdout" in spec else default_output(name, argv, spec))
    sys.stderr.write(spec.get("stderr", ""))
    sys.stdout.flush()
    sys.exit(spec.get("exit", 0))
