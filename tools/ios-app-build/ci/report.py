"""Print a Markdown summary of native and guest build times.

Usage: report.py NATIVE_OUT [GUEST_OUT]

NATIVE_OUT holds times.tsv, apk.txt and header-cost.tsv from in-alpine.sh.
GUEST_OUT is the directory given to guest-run.sh (guest/times.tsv,
guest/apk.txt, guest/header-cost.tsv and guest-host.tsv). Ratios are guest
time divided by native time.
"""

import os
import sys

FIELDS = ["sample", "variant", "mode", "status", "wall", "compile", "link", "package", "compiled", "cached",
          "jobs", "sources"]


def read_times(path):
    rows = {}
    if os.path.exists(path):
        with open(path) as handle:
            for line in handle:
                values = line.rstrip("\n").split("\t")
                if len(values) == len(FIELDS):
                    row = dict(zip(FIELDS, values))
                    rows[(row["sample"], row["variant"], row["mode"])] = row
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


def header_cost(path):
    costs = {}
    if os.path.exists(path):
        with open(path) as handle:
            for line in handle:
                name, seconds = line.split()
                costs.setdefault(name, []).append(float(seconds))
    return {name: min(values) for name, values in costs.items()}


def ratio(guest, native):
    try:
        return f"{float(guest) / float(native):.0f}"
    except (TypeError, ValueError, ZeroDivisionError):
        return "-"


def mib(kib):
    try:
        return f"{int(kib) / 1024:.0f}"
    except (TypeError, ValueError):
        return "-"


def seconds(row, key="wall"):
    if not row:
        return "-"
    if row.get("status") != "0":
        return f"failed ({row.get('status')})"
    return row.get(key, "-")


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
    samples = sorted({key[0] for key in native} | {key[0] for key in guest})

    print(f"Toolchain: {native_apk.get('clang', '?')}; {native_apk.get('lld', '?')}; "
          f"Alpine {native_apk.get('alpine', '?')}")
    print()
    print("| Sample | Files | Build | Native s | Guest s | Ratio | Guest compile s | Guest link s "
          "| Guest package s | Guest peak RSS MiB |")
    print("|---|---:|---|---:|---:|---:|---:|---:|---:|---:|")
    for sample in samples:
        for variant, mode, label in (("device", "clean", "clean"), ("simulator", "clean", "clean, simulator"),
                                     ("device", "edit", "one file changed"), ("device", "j1", "clean, -j 1")):
            n, g = native.get((sample, variant, mode)), guest.get((sample, variant, mode))
            if not n and not g:
                continue
            h = host.get(f"build-{sample}-{variant}-{mode}", {})
            files = (n or g).get("sources", "-")
            print(f"| {sample} | {files} | {label} | {seconds(n)} | {seconds(g)} "
                  f"| {ratio(g and g['wall'], n and n['wall'])} | {seconds(g, 'compile')} | {seconds(g, 'link')} "
                  f"| {seconds(g, 'package')} | {mib(h.get('rss'))} |")
    print()
    if guest_dir:
        install = host.get("install", {})
        print(f"apk add: native {native_apk.get('apk_add_seconds', '-')} s, guest "
              f"{guest_apk.get('apk_add_seconds', '-')} s (ratio "
              f"{ratio(guest_apk.get('apk_add_seconds'), native_apk.get('apk_add_seconds'))}), guest peak RSS "
              f"{mib(install.get('rss'))} MiB.")
    native_cost = header_cost(os.path.join(native_dir, "header-cost.tsv"))
    guest_cost = header_cost(os.path.join(guest_dir, "guest", "header-cost.tsv")) if guest_dir else {}
    if native_cost or guest_cost:
        print()
        print("clang -fsyntax-only, fastest of three: empty file native "
              f"{native_cost.get('empty', '-')} s, guest {guest_cost.get('empty', '-')} s; all mini-SDK headers "
              f"native {native_cost.get('headers', '-')} s, guest {guest_cost.get('headers', '-')} s.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
