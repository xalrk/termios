"""Print a Markdown summary of native and guest build times.

Usage: report.py NATIVE_OUT [GUEST_OUT]

NATIVE_OUT holds times.tsv and apk.txt from in-alpine.sh. GUEST_OUT is the
directory given to guest-run.sh (guest/times.tsv, guest/apk.txt and
guest-host.tsv). Ratios are guest time divided by native time.
"""

import os
import sys


def read_times(path):
    rows = {}
    if not os.path.exists(path):
        return rows
    with open(path) as handle:
        for line in handle:
            fields = line.rstrip("\n").split("\t")
            if len(fields) == 8:
                sample, variant, status, wall, compile_s, link, package, sources = fields
                rows[(sample, variant)] = {"status": status, "wall": wall, "compile": compile_s,
                                           "link": link, "package": package, "sources": sources}
    return rows


def read_keys(path):
    values = {}
    if os.path.exists(path):
        with open(path) as handle:
            for line in handle:
                key, _, value = line.rstrip("\n").partition("=")
                values[key] = value
    return values


def read_host(path):
    rows = {}
    if os.path.exists(path):
        with open(path) as handle:
            next(handle, None)
            for line in handle:
                step, status, wall, rss = line.rstrip("\n").split("\t")
                rows[step] = {"status": status, "wall": wall, "rss": rss}
    return rows


def ratio(guest, native):
    try:
        return f"{float(guest) / float(native):.1f}x"
    except (TypeError, ValueError, ZeroDivisionError):
        return "-"


def mib(kib):
    try:
        return f"{int(kib) / 1024:.0f}"
    except (TypeError, ValueError):
        return "-"


def main(argv):
    if not 1 <= len(argv) <= 2:
        print(__doc__.strip().split("\n")[2], file=sys.stderr)
        return 2
    native_dir = argv[0]
    guest_dir = argv[1] if len(argv) == 2 else None
    native = read_times(os.path.join(native_dir, "times.tsv"))
    native_apk = read_keys(os.path.join(native_dir, "apk.txt"))
    guest = read_times(os.path.join(guest_dir, "guest", "times.tsv")) if guest_dir else {}
    guest_apk = read_keys(os.path.join(guest_dir, "guest", "apk.txt")) if guest_dir else {}
    host = read_host(os.path.join(guest_dir, "guest-host.tsv")) if guest_dir else {}

    print(f"Toolchain: {native_apk.get('clang', '?')}; {native_apk.get('lld', '?')}; "
          f"Alpine {native_apk.get('alpine', '?')}")
    print()
    if guest_dir:
        print("| Step | Native s | Guest s | Ratio | Guest peak RSS MiB |")
        print("|---|---:|---:|---:|---:|")
        install = host.get("install", {})
        print(f"| apk add | {native_apk.get('apk_add_seconds', '-')} | {guest_apk.get('apk_add_seconds', '-')} "
              f"| {ratio(guest_apk.get('apk_add_seconds'), native_apk.get('apk_add_seconds'))} "
              f"| {mib(install.get('rss'))} |")
        baseline = host.get("baseline", {})
        print(f"| guest start and exit | - | {baseline.get('wall', '-')} | - | {mib(baseline.get('rss'))} |")
        print()
        print("| Sample | Variant | Files | Native compile s | Guest compile s | Ratio "
              "| Native link s | Guest link s | Ratio | Native total s | Guest total s | Ratio | Guest peak RSS MiB |")
        print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    else:
        print(f"apk add: {native_apk.get('apk_add_seconds', '-')} s")
        print()
        print("| Sample | Variant | Files | Status | Compile s | Link s | Package s | Total s |")
        print("|---|---|---:|---:|---:|---:|---:|---:|")
    for key in sorted(set(native) | set(guest)):
        n, g = native.get(key, {}), guest.get(key, {})
        sample, variant = key
        if guest_dir:
            h = host.get(f"build-{sample}-{variant}", {})
            g_total = g.get("wall", "-") if g.get("status") == "0" else f"failed ({g.get('status', '-')})"
            print(f"| {sample} | {variant} | {n.get('sources', g.get('sources', '-'))} "
                  f"| {n.get('compile', '-')} | {g.get('compile', '-')} | {ratio(g.get('compile'), n.get('compile'))} "
                  f"| {n.get('link', '-')} | {g.get('link', '-')} | {ratio(g.get('link'), n.get('link'))} "
                  f"| {n.get('wall', '-')} | {g_total} | {ratio(g.get('wall'), n.get('wall'))} "
                  f"| {mib(h.get('rss'))} |")
        else:
            print(f"| {sample} | {variant} | {n.get('sources', '-')} | {n.get('status', '-')} "
                  f"| {n.get('compile', '-')} | {n.get('link', '-')} | {n.get('package', '-')} | {n.get('wall', '-')} |")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
