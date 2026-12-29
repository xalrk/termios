#!/usr/bin/env python3
"""Summarize failing system calls in an emulator trace or a native strace log.

  trace_summary.py ish TRACE CALLS_C   emulator built with -Dlog=strace; CALLS_C is
                                       kernel/arch/arm64/calls.c (syscall names, stubs)
  trace_summary.py strace TRACE        output of strace -f -o TRACE

Prints a Markdown table: system call, errno, count, first example. For the
emulator it also lists every stubbed or missing system call that was hit.
Standard library only.
"""

import collections
import errno
import re
import sys

TABLE = re.compile(r"\[(\d+)\]\s*=\s*\(syscall_t\)\s*(\w+),?\s*(?://\s*(\S+))?")
ISH_CALL = re.compile(r"^(\d+) call (\d+)\s+(\(fast\))?\s*(.*?)\s*= 0x([0-9a-f]+)\s*$")
ISH_STUB = re.compile(r"^(\d+)\((.*?)\) (stub|missing) syscall (\d+)")
STRACE = re.compile(r"^(\d+)\s+(\w+)\((.*)\)\s+= -1 (E\w+)")


def syscall_names(calls_c):
    names, stubs = {}, set()
    for line in open(calls_c):
        m = TABLE.search(line)
        if not m:
            continue
        num, func, comment = int(m.group(1)), m.group(2), m.group(3)
        if func == "syscall_stub":
            stubs.add(num)
            names[num] = comment or f"syscall_{num}"
        else:
            names[num] = func[4:] if func.startswith("sys_") else func
    return names, stubs


def signed(value_hex, fast):
    value = int(value_hex, 16)
    bits = 32 if fast or value < (1 << 32) else 64
    if value >= 1 << (bits - 1):
        value -= 1 << bits
    return value


def table(rows, title):
    print(f"#### {title}\n")
    if not rows:
        print("None.\n")
        return
    print("| System call | Error | Count | Example |")
    print("|---|---|---:|---|")
    for (name, err), (count, example) in sorted(rows.items(), key=lambda kv: -kv[1][0]):
        example = example.replace("|", "\\|")[:160]
        print(f"| {name} | {err} | {count} | `{example}` |")
    print()


def summarize_ish(path, calls_c):
    names, stubs = syscall_names(calls_c)
    errors = collections.OrderedDict()
    hit_stubs = collections.Counter()
    for line in open(path, errors="replace"):
        line = line.rstrip("\n")
        m = ISH_STUB.match(line)
        if m:
            hit_stubs[(int(m.group(4)), m.group(3), m.group(2))] += 1
            continue
        m = ISH_CALL.match(line)
        if not m:
            continue
        num, fast, detail, value = int(m.group(2)), bool(m.group(3)), m.group(4), m.group(5)
        result = signed(value, fast)
        if -4095 <= result < 0:
            name = names.get(num, f"syscall_{num}") + (" (fast path)" if fast else "")
            err = errno.errorcode.get(-result, str(-result))
            key = (f"{name} [{num}]", err)
            count, example = errors.get(key, (0, detail))
            errors[key] = (count + 1, example)
    table(errors, "System calls that returned an error under the emulator")
    print("#### Stubbed or missing system calls hit\n")
    if not hit_stubs:
        print("None.\n")
    else:
        print("| Number | Name | Kind | Calling program | Count |")
        print("|---:|---|---|---|---:|")
        for (num, kind, comm), count in sorted(hit_stubs.items()):
            print(f"| {num} | {names.get(num, '?')} | {kind} (returns ENOSYS) | {comm} | {count} |")
        print()


def summarize_strace(path):
    errors = collections.OrderedDict()
    for line in open(path, errors="replace"):
        m = STRACE.match(line)
        if not m:
            continue
        key = (m.group(2), m.group(4))
        count, example = errors.get(key, (0, f"{m.group(2)}({m.group(3)})"))
        errors[key] = (count + 1, example)
    table(errors, "System calls that returned an error natively (strace)")


def main():
    if len(sys.argv) >= 4 and sys.argv[1] == "ish":
        summarize_ish(sys.argv[2], sys.argv[3])
    elif len(sys.argv) >= 3 and sys.argv[1] == "strace":
        summarize_strace(sys.argv[2])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
