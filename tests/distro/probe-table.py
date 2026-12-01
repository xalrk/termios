"""Compare sysprobe output under the emulator with the native run.

Usage: probe-table.py NATIVE.txt GUEST.out [AREA]
Prints tab-separated rows (area, probe, status, detail) for results.tsv:
works when the guest result is "ok", same when the guest matches a native
non-ok result (for example ENOSYS for io_uring on both), fails otherwise.
"""
import re
import sys


def parse(path):
    out = {}
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return out
    for line in text.splitlines():
        m = re.match(r"PROBE (\S+) (\S+) (.*?) \| repro: (.*)$", line)
        if m:
            out[m.group(1)] = (m.group(2), m.group(3), m.group(4))
    return out


def clean(s):
    return s.replace("\t", " ").replace("\n", " ")[:300]


def main():
    native = parse(sys.argv[1])
    guest = parse(sys.argv[2])
    area = sys.argv[3] if len(sys.argv) > 3 else "kernel"
    for name in list(native) + [n for n in guest if n not in native]:
        n = native.get(name)
        g = guest.get(name)
        repro = (n or g)[2]
        if g is None:
            status, detail = "fails", "no result under the emulator (probe program stopped early)"
        else:
            if g[0] == "ok":
                status = "works"
            elif n and n[0] == g[0]:
                status = "same"
            else:
                status = "fails"
            detail = "emulator: %s %s" % (g[0], g[1])
        if n:
            detail += "; native: %s %s" % (n[0], n[1])
        detail += "; repro: " + repro
        print("\t".join([area, name, status, clean(detail)]))


if __name__ == "__main__":
    main()
