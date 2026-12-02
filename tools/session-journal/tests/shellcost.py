#!/usr/bin/env python3
"""Measure the shell operations a prompt hook can use, per operation.

    python3 shellcost.py [N]

Each shell runs a loop of N iterations with and without the operation; the
difference divided by N is the cost of one operation. Prints a Markdown
table. Shells that are not installed are skipped.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import time

# Seconds allowed for one loop; a loop that hangs is reported as "timeout".
TIMEOUT = int(os.environ.get("SHELLCOST_TIMEOUT") or 120)
LOOP = 'i=0; while [ $i -lt %d ]; do %s; i=$((i+1)); done'


def timed(argv, env=None):
    t0 = time.monotonic()
    try:
        subprocess.run(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, check=False,
                       timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return float("nan")
    return time.monotonic() - t0


def per_op(shell, op, n, setup=":"):
    base = timed([shell, "-c", setup + "; " + LOOP % (n, ":")])
    with_op = timed([shell, "-c", setup + "; " + LOOP % (n, op)])
    return max(with_op - base, 0.0) / n * 1000.0


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 200
    tmp = tempfile.mkdtemp(prefix="shellcost.")
    log = os.path.join(tmp, "log")
    hist = os.path.join(tmp, "hist")
    with open(hist, "w") as f:
        for i in range(500):
            f.write("command number %d --with arguments\n" % i)
    rows = []
    ops = [
        ("command substitution of a builtin `$(:)`", "x=$(:)"),
        ("append one line to a file (builtin printf)", "printf 'x\\t%%s\\n' \"$PWD\" >>%s" % log),
        ("read /proc/uptime (builtin read)", "read u x </proc/uptime"),
        ("`[ FILE -nt FILE ]`", "[ %s -nt /etc/passwd ]" % log),
        ("run /bin/true (fork and exec)", "/bin/true"),
        ("last line of a 500-line file (read loop)",
         "while IFS= read -r l; do x=$l; done <%s" % hist),
        ("last line of a 500-line file (`tail -n 1`)", "x=$(tail -n 1 %s)" % hist),
    ]
    for shell in ("sh", "bash", "zsh"):
        path = shutil.which(shell)
        if not path:
            continue
        for label, op in ops:
            sys.stderr.write("shellcost: %s: %s\n" % (shell, label))
            sys.stderr.flush()
            rows.append((shell, label, per_op(path, op, n)))
        if shell in ("bash", "zsh"):
            setup = "zmodload zsh/datetime" if shell == "zsh" else ":"
            rows.append((shell, "read `$EPOCHREALTIME`", per_op(path, "t=$EPOCHREALTIME", n, setup)))
    for label, argv in (("python3 -c pass", ["python3", "-c", "pass"]),
                        ("python3 -S -c pass", ["python3", "-S", "-c", "pass"]),
                        ("python3 -I -S -c pass", ["python3", "-I", "-S", "-c", "pass"])):
        if shutil.which(argv[0]):
            samples = sorted(timed(argv) for _ in range(5))
            rows.append(("python3", label + " (median of 5, whole process)", samples[2] * 1000.0))
    shutil.rmtree(tmp, ignore_errors=True)
    print("| Shell | Operation | ms per operation |")
    print("|---|---|---|")
    for shell, label, ms in rows:
        print("| %s | %s | %s |" % (shell, label, "timeout" if ms != ms else "%.3f" % ms))


if __name__ == "__main__":
    main()
