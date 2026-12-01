#!/usr/bin/env python3
"""Runtime benchmark: the same programs under the ish interpreter and natively.

The guest is a fakefs run by ``ish -f``; the native side is a chroot holding an
identical copy of that guest (see bench-prepare.sh), so both sides execute the
same binaries on the same host CPU. For every workload the script records the
median wall time, the peak resident memory of the host process tree (for the
guest that is the single ``ish`` process) and whether the outputs agree.

Subcommands:
  bundle PATH MIB         write a synthetic ES module of about MIB MiB
  run --ish ISH --fakefs DIR --native-root DIR --out DIR [--budget S]
                          run the workloads; must be started as root (chroot),
                          the guest is run as the invoking sudo user

Standard library only.
"""

import argparse
import datetime
import hashlib
import json
import os
import platform
import re
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time

PATH = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
ENV = {"PATH": PATH, "HOME": "/root", "LANG": "C.UTF-8", "TERM": "dumb", "NO_COLOR": "1"}
PRELUDE = f"export PATH={PATH} HOME=/root LANG=C.UTF-8 TERM=dumb NO_COLOR=1; cd /bench || exit 99; "
CRASH = re.compile(r"SAFETY-VALVE|Segmentation fault|Bun has crashed|[Ii]llegal instruction|"
                   r"page fault on|Assertion failed|HOST CRASH")
# Diagnostics worth reporting even when the workload succeeds.
NOTICE = re.compile(r"(?i)unimplemented|unsupported|unknown syscall|not implemented|stub")

# name, group, command, guest repeats, native repeats, guest timeout (s)
WORKLOADS = [
    ("sh -c true", "startup", "true", 5, 5, 60),
    ("bun --version", "startup", "bun --version", 3, 5, 120),
    ("node --version", "startup", "node --version", 3, 5, 120),
    ("bun -e console.log(1)", "startup", "bun -e 'console.log(1)'", 3, 5, 180),
    ("node -e console.log(1)", "startup", "node -e 'console.log(1)'", 3, 5, 180),
    ("shell loop, 20k iterations", "shell", "i=0; s=0; while [ $i -lt 20000 ]; do s=$((s+i)); i=$((i+1)); done; echo $s", 3, 5, 300),
    ("spawn 200 processes", "shell", "i=0; while [ $i -lt 200 ]; do /bin/true; i=$((i+1)); done; echo $i", 3, 5, 300),
    ("git status", "tools", "cd /bench/repo && git status --porcelain >/tmp/out.txt; rc=$?; sort /tmp/out.txt | sha1sum; exit $rc", 3, 5, 300),
    ("rg search", "tools", "echo | rg --count-matches --sort path static /bench/repo >/tmp/out.txt 2>/tmp/err.txt; rc=$?; cat /tmp/err.txt >&2; sha1sum </tmp/out.txt; wc -l </tmp/out.txt; exit $rc", 3, 5, 300),
    ("bun JSON 4.6 MB", "json", "bun json.js 40000", 3, 5, 600),
    ("node JSON 4.6 MB", "json", "node json.js 40000", 3, 5, 600),
    ("bun CPU, JIT", "cpu", "bun cpu.js 3000", 3, 5, 600),
    ("node CPU, JIT", "cpu", "node cpu.js 3000", 3, 5, 600),
    ("bun CPU, no JIT", "cpu", "BUN_JSC_useJIT=0 JSC_useJIT=0 bun cpu.js 1000", 3, 5, 600),
    ("node CPU, --jitless", "cpu", "node --jitless cpu.js 1000", 3, 5, 600),
    ("bun import 24 MiB bundle", "modules", "bun load.mjs /bench/bundle.mjs", 1, 3, 900),
    ("node import 24 MiB bundle", "modules", "node load.mjs /bench/bundle.mjs", 1, 3, 900),
]
# rg gets a pipe and guest files as stdio: when a guest fd 0-2 is the host's
# /dev/null or a host regular file (as the harness passes them), guest poll()
# on it fails with EPERM and the Rust runtime aborts at startup.
# Workloads whose first run warms caches (index refresh, page cache) and is not timed.
WARMUP = {"git status", "rg search"}
NATIVE_TIMEOUT = 300


def write_bundle(path, mib):
    target = int(mib * 1024 * 1024)
    size = 0
    count = 0
    with open(path, "w") as out:
        out.write("// Synthetic bundle for module-loading benchmarks.\n")
        while size < target:
            chunk = (
                f"export function f{count}(a, b) {{\n"
                f"  const x = a * {count % 97 + 1} + b;\n"
                f"  let s = 0;\n"
                f"  for (let k = 0; k < (x & 7); k++) s = (s + k * {count % 13 + 1}) ^ x;\n"
                f"  const o = {{ id: {count}, name: 'fn{count}', tags: ['t{count % 5}', 't{count % 11}'], v: s }};\n"
                f"  return (o.v + o.tags.length + o.name.length) | 0;\n"
                f"}}\n"
            )
            out.write(chunk)
            size += len(chunk)
            count += 1
        out.write(f"export const count = {count};\n")
    print(f"{path}: {count} functions, {os.path.getsize(path)} bytes")


def run_once(argv, timeout, user=None, group=None):
    """Run argv; return (seconds, exit code or None on timeout, peak RSS KiB, stdout, stderr)."""
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        kwargs = {}
        if user is not None:
            kwargs = {"user": user, "group": group, "extra_groups": []}
        start = time.perf_counter()
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                                env=ENV, start_new_session=True, **kwargs)
        result = {}

        def waiter():
            _, status, usage = os.wait4(proc.pid, 0)
            result["end"] = time.perf_counter()
            result["status"] = status
            result["usage"] = usage

        thread = threading.Thread(target=waiter, daemon=True)
        thread.start()
        thread.join(timeout)
        timed_out = thread.is_alive()
        if timed_out:
            os.killpg(proc.pid, signal.SIGKILL)
            thread.join()
        else:
            try:  # clean up anything the command left running in its session
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        code = os.waitstatus_to_exitcode(result["status"])
        proc.returncode = code
        out.seek(0)
        err.seek(0)
        text = out.read().decode("utf-8", "replace")
        errors = err.read().decode("utf-8", "replace")
    seconds = result["end"] - start
    return seconds, None if timed_out else code, result["usage"].ru_maxrss, text, errors


def measure(argv_for, command, repeats, timeout, warmup, user=None, group=None):
    argv = argv_for(PRELUDE + command)
    samples, rss, output, status, detail, notices, errors = [], 0, None, "ok", "", [], ""
    if warmup:
        run_once(argv, timeout, user, group)
    for _ in range(repeats):
        seconds, code, maxrss, text, errors = run_once(argv, timeout, user, group)
        rss = max(rss, maxrss)
        for line in errors.splitlines():
            if NOTICE.search(line) and line.strip()[:300] not in notices and len(notices) < 20:
                notices.append(line.strip()[:300])
        if code is None:
            status, detail = "timeout", f"killed after {timeout}s: " + (text + errors).strip()[-400:]
            break
        if code != 0 or CRASH.search(text + errors):
            status, detail = "fail", f"exit {code}: " + (text + errors).strip()[-800:]
            break
        if output is not None and text != output:
            status, detail = "unstable", "output changed between repeats"
            break
        output = text
        samples.append(seconds)
    return {
        "status": status,
        "median_s": round(statistics.median(samples), 4) if samples and status == "ok" else None,
        "samples_s": [round(s, 4) for s in samples],
        "peak_rss_kib": rss,
        "output": (output or "").strip()[-300:],
        "detail": detail,
        "notices": notices,
        "stderr_tail": errors.strip()[-600:] if errors else "",
    }


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def capture(argv):
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=120, env=ENV).stdout.strip()
    except (OSError, subprocess.SubprocessError) as exc:
        return f"unavailable: {exc}"


def host_info(native_root):
    cpu = {}
    for line in capture(["lscpu"]).splitlines():
        key, _, value = line.partition(":")
        if key.strip() in ("Architecture", "CPU(s)", "Model name", "Vendor ID", "BogoMIPS", "Flags"):
            cpu[key.strip()] = value.strip()
    mem = capture(["sh", "-c", "grep MemTotal /proc/meminfo"])
    chroot = ["chroot", native_root, "/bin/sh", "-c"]
    return {
        "kernel": platform.release(),
        "machine": platform.machine(),
        "cpu": cpu,
        "memory": mem,
        "guest": {
            "os": capture(chroot + ["cat /etc/alpine-release"]),
            "bun": capture(chroot + [f"PATH={PATH}; bun --version"]),
            "node": capture(chroot + [f"PATH={PATH}; node --version"]),
            "git": capture(chroot + [f"PATH={PATH}; git --version"]),
            "ripgrep": capture(chroot + [f"PATH={PATH}; rg --version | head -1"]),
            "packages": capture(chroot + ["apk info -v 2>/dev/null | sort"]).splitlines(),
        },
    }


def fmt_s(value):
    if value is None:
        return "n/a"
    return f"{value:.3f}" if value < 10 else f"{value:.1f}"


def fmt_mib(kib):
    return f"{kib / 1024:.0f}" if kib else "n/a"


def markdown(report):
    lines = [
        "| Workload | Guest (s) | Native (s) | Guest / native | Guest peak RSS (MiB) | Native peak RSS (MiB) | Notes |",
        "|---|---:|---:|---:|---:|---:|---|",
    ]
    for row in report["rows"]:
        guest, native = row.get("guest") or {}, row.get("native") or {}
        notes = []
        for side, data in (("guest", guest), ("native", native)):
            if data and data["status"] != "ok":
                notes.append(f"{side} {data['status']}")
        if row.get("skipped"):
            notes.append(row["skipped"])
        if row.get("outputs_match") is False:
            notes.append("outputs differ")
        ratio = f"{row['ratio']:.1f}x" if row.get("ratio") else "n/a"
        lines.append(f"| {row['name']} | {fmt_s(guest.get('median_s'))} | {fmt_s(native.get('median_s'))} | {ratio} "
                     f"| {fmt_mib(guest.get('peak_rss_kib'))} | {fmt_mib(native.get('peak_rss_kib'))} | {'; '.join(notes)} |")
    for extra in report.get("guest_only", []):
        lines.append(f"| {extra['name']} | {fmt_s(extra['seconds'])} | n/a | n/a | n/a | n/a | guest only |")
    return "\n".join(lines) + "\n"


def run(args):
    if os.geteuid() != 0:
        sys.exit("run must be started as root (it uses chroot for the native side)")
    user = int(os.environ.get("SUDO_UID", "0")) or None
    group = int(os.environ.get("SUDO_GID", "0")) if user else None

    def guest_argv(script):
        return [args.ish, "-f", args.fakefs, "/bin/sh", "-c", script]

    def native_argv(script):
        return ["chroot", args.native_root, "/bin/sh", "-c", script]

    report = {
        "schema": 1,
        "generated": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "commit": os.environ.get("GITHUB_SHA", ""),
        "ish": {"path": args.ish, "sha256": sha256(args.ish)},
        "host": host_info(args.native_root),
        "method": "median wall time of repeated runs; each run starts a fresh process "
                  "(guest: ish -f FAKEFS /bin/sh -c CMD; native: chroot ROOT /bin/sh -c CMD); "
                  "peak RSS is ru_maxrss of that process tree",
        "rows": [],
        "guest_only": [],
    }
    if args.prepare_json and os.path.exists(args.prepare_json):
        with open(args.prepare_json) as stream:
            prep = json.load(stream)
        report["prepare"] = prep
        if prep.get("apk_add_seconds") is not None:
            report["guest_only"].append({"name": f"apk add {prep.get('packages', '')}", "seconds": prep["apk_add_seconds"]})

    started = time.monotonic()
    for name, group_name, command, guest_repeats, native_repeats, guest_timeout in WORKLOADS:
        row = {"name": name, "group": group_name, "command": command}
        report["rows"].append(row)
        if time.monotonic() - started > args.budget:
            row["skipped"] = "time budget reached"
            print(f"--- {name}: skipped (budget)", flush=True)
            continue
        print(f"--- {name}", flush=True)
        warm = name in WARMUP
        row["native"] = measure(native_argv, command, native_repeats, NATIVE_TIMEOUT, warm)
        print(f"    native {row['native']['status']} {row['native']['median_s']}s rss={row['native']['peak_rss_kib']}KiB", flush=True)
        row["guest"] = measure(guest_argv, command, guest_repeats, guest_timeout, warm, user, group)
        print(f"    guest  {row['guest']['status']} {row['guest']['median_s']}s rss={row['guest']['peak_rss_kib']}KiB", flush=True)
        for side in ("native", "guest"):
            if row[side]["detail"]:
                print(f"    {side}: {row[side]['detail']}", flush=True)
            for line in row[side]["notices"]:
                print(f"    {side} stderr: {line}", flush=True)
        if row["guest"]["status"] == "ok" and row["native"]["status"] == "ok":
            row["outputs_match"] = row["guest"]["output"] == row["native"]["output"]
            if not row["outputs_match"]:
                for side in ("native", "guest"):
                    print(f"    {side} output: {row[side]['output']!r}", flush=True)
                    print(f"    {side} stderr: {row[side]['stderr_tail']!r}", flush=True)
            if row["native"]["median_s"]:
                row["ratio"] = round(row["guest"]["median_s"] / row["native"]["median_s"], 2)
        subprocess.run(["pkill", "-KILL", "-x", "ish"], check=False)

    os.makedirs(args.out, exist_ok=True)
    with open(os.path.join(args.out, "bench.json"), "w") as stream:
        json.dump(report, stream, indent=2)
        stream.write("\n")
    table = markdown(report)
    with open(os.path.join(args.out, "bench.md"), "w") as stream:
        stream.write(table)
    print(table)
    if user is not None:
        for name in ("bench.json", "bench.md"):
            os.chown(os.path.join(args.out, name), user, group)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    bundle = sub.add_parser("bundle")
    bundle.add_argument("path")
    bundle.add_argument("mib", type=float)
    runner = sub.add_parser("run")
    runner.add_argument("--ish", required=True)
    runner.add_argument("--fakefs", required=True)
    runner.add_argument("--native-root", required=True)
    runner.add_argument("--out", required=True)
    runner.add_argument("--prepare-json")
    runner.add_argument("--budget", type=float, default=1200, help="seconds after which remaining workloads are skipped")
    args = parser.parse_args()
    if args.cmd == "bundle":
        write_bundle(args.path, args.mib)
    else:
        args.ish = os.path.abspath(args.ish)
        args.fakefs = os.path.abspath(args.fakefs)
        args.native_root = os.path.abspath(args.native_root)
        run(args)


if __name__ == "__main__":
    main()
