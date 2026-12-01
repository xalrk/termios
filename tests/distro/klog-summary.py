"""Summarise emulator diagnostics written to fd 666 by a guest run.

Usage: klog-summary.py CALLS_C KLOG [--json]

Counts "missing syscall N", "stub syscall N", illegal instructions, unsupported
futex operations and FIXME lines, and names the syscalls from the AArch64
table in kernel/arch/arm64/calls.c (plus the asm-generic numbers the table
leaves out).
"""
import collections
import json
import re
import sys

# asm-generic numbers that kernel/arch/arm64/calls.c does not list.
EXTRA = {
    244: "arch_specific_244", 292: "io_pgetevents", 294: "kexec_file_load",
    424: "pidfd_send_signal", 428: "open_tree", 429: "move_mount",
    430: "fsopen", 431: "fsconfig", 432: "fsmount", 433: "fspick",
    440: "process_madvise", 441: "epoll_pwait2", 442: "mount_setattr",
    443: "quotactl_fd", 444: "landlock_create_ruleset",
    445: "landlock_add_rule", 446: "landlock_restrict_self",
    447: "memfd_secret", 448: "process_mrelease", 449: "futex_waitv",
    450: "set_mempolicy_home_node", 451: "cachestat", 452: "fchmodat2",
    453: "map_shadow_stack", 454: "futex_wake", 455: "futex_wait",
    456: "futex_requeue", 457: "statmount", 458: "listmount",
    459: "lsm_get_self_attr", 460: "lsm_set_self_attr",
    461: "lsm_list_modules", 462: "mseal", 463: "setxattrat",
    464: "getxattrat", 465: "listxattrat", 466: "removexattrat",
    467: "open_tree_attr", 468: "file_getattr", 469: "file_setattr",
}


def names(calls_c):
    table = dict(EXTRA)
    pat = re.compile(r"\[(\d+)(?:\s*\.\.\.\s*(\d+))?\]\s*=\s*\(syscall_t\)\s*(\w+),?\s*(?://\s*(\w+))?")
    try:
        text = open(calls_c, encoding="utf-8").read()
    except OSError:
        return table
    for m in pat.finditer(text):
        lo = int(m.group(1))
        hi = int(m.group(2) or lo)
        func, comment = m.group(3), m.group(4)
        name = comment or re.sub(r"^sys_", "", func)
        for n in range(lo, hi + 1):
            table[n] = name
    return table


def main():
    calls_c, klog = sys.argv[1], sys.argv[2]
    want_json = "--json" in sys.argv
    table = names(calls_c)
    missing = collections.Counter()
    stub = collections.Counter()
    ill = collections.Counter()
    other = collections.Counter()
    try:
        lines = open(klog, encoding="utf-8", errors="replace").read().splitlines()
    except OSError:
        lines = []
    for line in lines:
        m = re.search(r"\((.*?)\) (missing|stub) syscall (\d+)", line)
        if m:
            n = int(m.group(3))
            key = "%s(%d) by %s" % (table.get(n, "?"), n, m.group(1))
            (missing if m.group(2) == "missing" else stub)[key] += 1
            continue
        m = re.search(r"illegal instruction at (0x[0-9a-f]+): insn=(0x[0-9a-f]+)", line)
        if m:
            ill["insn " + m.group(2)] += 1
            continue
        if "SYS_FUTEX: unsupported" in line:
            m = re.search(r"op=(\d+).*comm=(\S+)", line)
            other["futex op %s by %s" % (m.group(1), m.group(2)) if m else "futex op"] += 1
        elif line.startswith("GUEST_FATAL"):
            m = re.search(r"sig=(\d+)", line)
            other["guest killed by signal " + (m.group(1) if m else "?")] += 1
        elif line.startswith("FIXME") or "SAFETY-VALVE" in line:
            other[line[:80]] += 1
    if want_json:
        json.dump({"missing": missing, "stub": stub, "illegal": ill, "other": other}, sys.stdout)
        return
    parts = []
    for label, c in (("missing", missing), ("ENOSYS stub", stub), ("SIGILL", ill), ("other", other)):
        if c:
            parts.append(label + ": " + ", ".join("%s x%d" % kv for kv in c.most_common(8)))
    print("; ".join(parts))


if __name__ == "__main__":
    main()
