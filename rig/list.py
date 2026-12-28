import fnmatch, os, sys
d, shard, shards = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
files = ["syscalls", "syscalls-ipc", "pty", "math", "fcntl-locktests", "mm", "sched"]
only = [l.strip() for l in open("rig/only.txt") if l.strip() and l[0] != "#"]
skip = [l.strip() for l in open("rig/skip.txt") if l.strip() and l[0] != "#"]
seen, tests = set(), []
for f in files:
    p = os.path.join(d, f)
    if not os.path.exists(p):
        continue
    for line in open(p):
        line = line.strip()
        if not line or line[0] == "#":
            continue
        parts = line.split(None, 1)
        if len(parts) < 2 or parts[0] in seen:
            continue
        tag, cmd = parts
        if any(fnmatch.fnmatch(tag, s) for s in skip):
            continue
        if only and not any(fnmatch.fnmatch(tag, o) for o in only):
            continue
        seen.add(tag)
        tests.append((tag, cmd))
if only: # a closer look: each of them three times on every machine
    for n in range(3):
        for tag, cmd in tests:
            print("%s.%d\t%s" % (tag, n, cmd))
    sys.exit()
for i, (tag, cmd) in enumerate(tests):
    if i % shards == shard:
        print(tag + "\t" + cmd)
