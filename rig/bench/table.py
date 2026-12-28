import collections, statistics, sys
rows = collections.defaultdict(lambda: collections.defaultdict(list)); names = []
for line in open(sys.argv[1]):
    p = line.split()
    if len(p) < 4 or p[2] not in ("ms", "ops"): print("odd:", line.strip()); continue
    if p[0] not in names: names.append(p[0])
    v = float(p[3]) if p[3].replace(".", "").isdigit() else None
    if v is None: print("odd:", line.strip()); continue
    if p[2] == "ms" and p[4] != "0": rows[p[1] + " " + p[2]][p[0]].append((v, "!")); continue
    rows[p[1] + " " + p[2]][p[0]].append((v, ""))
print("%-22s" % "", *("%-34s" % n for n in names))
for k, r in rows.items():
    cells = []
    for n in names:
        vs = r.get(n, [])
        cells.append("%-34s" % (("%.0f" % statistics.median(v for v, _ in vs) + "  [" + " ".join("%.0f%s" % x for x in sorted(vs)) + "]") if vs else "-"))
    print("%-22s" % k, *cells)
