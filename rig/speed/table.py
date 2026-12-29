# table.py DIR: medians and ranges of DIR/{native,old,new}.*.txt, and the host calls of DIR/calls.
import glob, os, re, statistics, sys
d = sys.argv[1]
got = {}
for lane in ("native", "old", "new"):
    for path in glob.glob(f"{d}/{lane}.*.txt"):
        for line in open(path):
            m = re.fullmatch(r"(\w+) ([\d.]+)\n", line)
            if m:
                got.setdefault(m[1], {}).setdefault(lane, []).append(float(m[2]))
def show(v):
    return "-" if not v else f"{statistics.median(v):.1f} ({min(v):.1f}-{max(v):.1f})"
print("| operation, us | native | old | new | new/old |\n|---|---|---|---|---|")
for name, lanes in got.items():
    old, new = lanes.get("old"), lanes.get("new")
    r = f"{statistics.median(new) / statistics.median(old):.2f}" if old and new else "-"
    if old and new and not (max(new) < min(old) or min(new) > max(old)):
        r += " (within the spread)"
    print(f"| {name} | {show(lanes.get('native'))} | {show(old)} | {show(new)} | {r} |")
def calls(path):
    out = {}
    if os.path.exists(path):
        for line in open(path):
            p = line.split()
            if len(p) >= 5 and re.fullmatch(r"[\d.]+", p[0]) and p[3].isdigit() and p[-1] != "total":
                out[p[-1]] = int(p[3])
    return out
print("\nHost calls for each operation")
for path in sorted(glob.glob(f"{d}/calls/*.some")):
    base = path[:-5]
    lane, name, n = os.path.basename(base).split(".")
    some, none = calls(path), calls(base + ".none")
    rows = {k: (v - none.get(k, 0)) / int(n) for k, v in some.items()}
    rows = {k: v for k, v in rows.items() if v >= 0.05}
    print(f"{name} {lane}: {sum(rows.values()):.1f}: " + ", ".join(f"{k} {v:.1f}" for k, v in sorted(rows.items(), key=lambda x: -x[1])))
