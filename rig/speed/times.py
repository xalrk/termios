import sys, statistics as s
got = {}
for lane in ("native", "old", "new"):
    for l in open(f"{sys.argv[1]}/{lane}.times"):
        p = l.split()
        if len(p) == 3: got.setdefault(p[0], {}).setdefault(lane, []).append((float(p[1]), p[2]))
print("| start | native ms | old ms | new ms | new/old | new/native | status |\n|---|---|---|---|---|---|---|")
for k, v in got.items():
    f = lambda x: f"{s.median(a for a, _ in x):.1f} ({min(x)[0]:.1f}-{max(x)[0]:.1f})" if x else "-"
    m = lambda x: s.median(a for a, _ in x) if x else float("nan")
    n, o, w = (v.get(l) for l in ("native", "old", "new"))
    print(f"| {k} | {f(n)} | {f(o)} | {f(w)} | {m(w)/m(o):.3f} | {m(w)/m(n):.1f} | {sorted({b for x in (n, o, w) for _, b in x or []})} |")
