"""Checks the report written by tests/selftest-script/run.sh.

usage: python3 -I check_report.py OUT
"""
import json
import sys

out = sys.argv[1]
problems = []


def need(condition, message):
    if not condition:
        problems.append(message)


with open(out + "/report.json", encoding="utf-8") as f:
    report = json.load(f)
checks = report["checks"]
by_id = {c["id"]: c for c in checks}
statuses = {"PASS", "FAIL", "WARN", "SKIP", "INFO"}

need(report["format"] == "termios-selftest/1", "format is termios-selftest/1")
need(isinstance(report["facts"], dict) and report["facts"].get("format") == "termios-facts/1", "facts embedded")
need(sum(report["summary"].values()) == len(checks), "summary counts add up")
need(len(by_id) == len(checks), "every check appears once")
for c in checks:
    need(c["status"] in statuses, "status of %s is one of %s" % (c["id"], sorted(statuses)))
    need(isinstance(c["seconds"], (int, float)), "seconds of %s is a number" % c["id"])
    need(isinstance(c["detail"], str), "detail of %s is text" % c["id"])

# The crash: recorded as unfinished, and not run again by --resume.
crash = by_id.get("probe.default", {})
need(crash.get("status") == "FAIL" and crash.get("detail", "").startswith("did not finish"),
     "probe.default is recorded as unfinished: %r" % crash)
with open(out + "/crash.status") as f:
    need(f.read().strip() != "status 0", "the crashed run did not exit 0")
records = [json.loads(line) for line in open(out + "/records.jsonl", encoding="utf-8")]
counts = {}
for r in records:
    counts[r["id"]] = counts.get(r["id"], 0) + 1
need(counts.get("app.version") == 2, "app.version ran once (marker and result), not again on resume: %r"
     % counts.get("app.version"))
need(counts.get("probe.default") == 1, "probe.default was not run again on resume")

# Checks that must pass against the stubs, from every group.
for name in ["app.version", "signature.signed", "signature.app-group", "state.data-protection",
             "commands.help-format", "commands.alias", "commands.unknown", "commands.info",
             "commands.clipboard", "commands.features", "commands.dev-off", "policy.open-refuses-file",
             "policy.no-offload", "policy.clipboard-usage", "io.pipe-exact", "io.stdin-devnull",
             "io.cancel-command",
             "probe.return", "probe.exit", "probe.stdin-pipe", "probe.stdin-devnull", "probe.cancel",
             "web.serve", "web.open", "web.snapshot", "web.console", "fs.rename", "fs.hardlink",
             "fs.symlink", "fs.fsync", "fs.case", "ask.dialog", "ask.shortcut", "ask.keepalive",
             "compat.installed", "compat.info", "compat.battery-status", "compat.tts-engines",
             "compat.dialog-list", "compat.sensor-list", "compat.reload-settings", "compat.pkg-help",
             "compat.impossible-stub", "compat.usage-error", "policy.ble-usage", "policy.ble-scan-duration",
             "policy.ble-uuid", "policy.ble-write-data", "policy.ble-off"]:
    need(by_id.get(name, {}).get("status") == "PASS", "%s passes: %r" % (name, by_id.get(name)))
for name in ["memory.now", "bench.cpu", "bench.write", "fs.sparse", "memory.ceiling-anonymous",
             "memory.ceiling-file"]:
    need(by_id.get(name, {}).get("status") == "INFO", "%s is a measurement: %r" % (name, by_id.get(name)))
need(by_id.get("signature.profile-expiry", {}).get("detail") == "provisioning profile expires 2026-12-14T10:30:05Z",
     "the profile expiry is reported: %r" % by_id.get("signature.profile-expiry"))
need(by_id.get("io.terminal", {}).get("status") == "SKIP", "io.terminal is skipped without a terminal")
need(by_id.get("web.loopback-rule", {}).get("status") == "SKIP", "web.loopback-rule is skipped (the stub has no public page)")
need(isinstance(by_id.get("probe.return", {}).get("data"), list), "probe data is a list of lines")
need(by_id.get("memory.ceiling-anonymous", {}).get("detail", "").startswith("64 MiB touched"),
     "the allocation result is parsed")
need("stopping at 2752 MiB" in by_id.get("memory.ceiling-file", {}).get("detail", ""),
     "the file-backed ceiling is reported")

unexpected = [c["id"] for c in checks if c["status"] == "FAIL" and c["id"] != "probe.default"]
need(not unexpected, "no other check fails: %s" % ", ".join(unexpected))

text = open(out + "/report.txt", encoding="utf-8").read()
need("Termios self-test report (termios-selftest/1)" in text, "the text report has its header")
need("native-probe default" in text, "the text report lists the probe's lines")

if problems:
    print("\n".join("FAIL " + p for p in problems))
    sys.exit(1)
print("report OK: %d checks, summary %s" % (len(checks), report["summary"]))
