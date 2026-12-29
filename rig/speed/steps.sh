#!/usr/bin/env bash
# steps.sh OUT ROUNDS: times each commit of rig/speed/steps beside the others, and counts what the processor did.
set -u
out=$1 rounds=$2; mkdir -p "$out"; names=()
while read -r name sha; do
  (cd new && git fetch -q --depth 1 origin "$sha" && git worktree add -q --detach "../s-$name" "$sha" && cd "../s-$name" && git submodule update -q --init 2>/dev/null; make build-arm64-linux CC=clang > "../s-$name.log" 2>&1) || tail -5 "s-$name.log"
  names+=("$name")
done < rig/speed/steps
fs="$RUNNER_TEMP/new.fs"
cat > loads <<'V'
node node --jitless --max-old-space-size=512 -e 0
version node --version
python python3 -c pass
count python3 -c "x=0\nfor i in range(300000): x+=i*i%7"
V
sudo sysctl -q kernel.perf_event_paranoid=-1
python3 - "$rounds" "$fs" "$out" "${names[@]}" <<'P'
import subprocess, sys, statistics as st, collections
rounds, fs, out, names = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4:]
loads = {"node_as_started": ["node", "-e", "0"], "node": ["node", "--jitless", "--max-old-space-size=512", "-e", "0"], "version": ["node", "--version"], "python": ["python3", "-c", "pass"],
         "count": ["python3", "-c", "x=0\nfor i in range(300000): x+=i*i%7"], "sh": ["sh", "-c", "i=0; while [ $i -lt 30000 ]; do i=$((i+1)); done"]}
ev = []
for e in "task-clock instructions:u cycles:u branch-misses:u L1-dcache-load-misses:u L1-icache-load-misses:u stalled-cycles-frontend:u stalled-cycles-backend:u r22:u r7a:u r17:u".split():
    if subprocess.run(["perf", "stat", "-e", e, "true"], capture_output=True).returncode == 0: ev.append(e)
print("events", ev, flush=True)
ev = ",".join(ev)
import time
got = collections.defaultdict(list)
for r in range(rounds):
    for l, cmd in loads.items():
        for n in (names if r % 2 else names[::-1]):
            t = time.perf_counter(); p = subprocess.run(["perf", "stat", "-x,", "-e", ev, f"s-{n}/build-arm64-linux/ish", "-f", fs, "/usr/bin/env", *([] if l == "node_as_started" else ["ISH_NODE_NO_ARG_INJECTION=1"]), *cmd], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=120)
            got[l, n, "wall"].append(1000 * (time.perf_counter() - t))
            for line in p.stderr.splitlines():
                f = line.split(",")
                if len(f) > 3:
                    try: got[l, n, f[2].split(":")[0]].append(float(f[0]))
                    except ValueError: pass
with open(out + "/steps.md", "w") as o:
    for l in loads:
        kinds = [k for (a, b, k) in got if a == l and b == names[0]]
        print(f"== {l}: median (wall and task-clock in ms, then millions); lowest and highest of task-clock\n| step | " + " | ".join(kinds) + " |", file=o)
        for n in names:
            v = {k: got[l, n, k] for k in kinds}
            print(f"| {n} | " + " | ".join(f"{st.median(v[k]):.1f} ({min(v[k]):.1f}-{max(v[k]):.1f})" if k in ("task-clock", "wall") else f"{st.median(v[k])/1e6:.2f}" if v[k] else "-" for k in kinds) + " |", file=o)
P
