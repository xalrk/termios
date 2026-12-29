#!/usr/bin/env bash
# node.sh OUT ROUNDS: where the start of Node and Python goes. Times flags natively and in the new runtime, then profiles.
set -u
out=$1 rounds=$2
mkdir -p "$out"
ish=new/build-arm64-linux/ish fs="$RUNNER_TEMP/new.fs"
guest() { timeout -k 5 300 $ish -f "$fs" "$@" < /dev/null; }
native() { sudo timeout -k 5 300 chroot "$RUNNER_TEMP/root" "$@" < /dev/null; }
cat > variants.txt <<'V'
node_plain N node -e 0
node_version N node --version
node_jitless N node --jitless -e 0
node_nolazy N node --no-lazy -e 0
node_jitless_nolazy N node --jitless --no-lazy -e 0
node_heap N node --max-old-space-size=512 -e 0
node_jitless_heap N node --jitless --max-old-space-size=512 -e 0
node_as_today N node --jitless --no-lazy --max-old-space-size=512 -e 0
node_injected - node -e 0
node_jitless_single N node --jitless --single-threaded -e 0
node_nosnapshot N node --no-node-snapshot -e 0
python_pass - python3 -c pass
python_isolated - python3 -I -S -c pass
python_E_s - python3 -E -s -c pass
V
native /bin/sh -c '[ -e /proc/self ] || mount -t proc proc /proc'
guest /bin/sh -c '[ -e /proc/self ] || mount -t proc proc /proc'
# the start of the runtime itself is taken off by timing inside
cat > time.sh <<'T'
name=$1 mode=$2 n=$3; shift 3
[ "$mode" = N ] && export ISH_NODE_NO_ARG_INJECTION=1
exec python3 -I -c '
import subprocess, sys, time
name, n = sys.argv[1], int(sys.argv[2])
subprocess.run(sys.argv[3:], stdout=subprocess.DEVNULL)
for i in range(n):
    t = time.perf_counter(); r = subprocess.run(sys.argv[3:], stdout=subprocess.DEVNULL); t = time.perf_counter() - t
    print(f"{name} {t*1000:.2f} {r.returncode}", flush=True)
' "$name" "$n" "$@"
T
sudo cp time.sh "$RUNNER_TEMP/root/speed/time.sh"
guest /bin/sh -c 'cat > /speed/time.sh' < time.sh 2>/dev/null
timeout 60 $ish -f "$fs" /bin/sh -c 'cat > /speed/time.sh' < time.sh
for ((r = 1; r <= rounds; r++)); do
  while read -r name mode cmd; do
    native /bin/sh /speed/time.sh "$name" "$mode" 3 $cmd >> "$out/native.times" 2>> "$out/native.err"
    guest /bin/sh /speed/time.sh "$name" "$mode" 1 $cmd >> "$out/guest.times" 2>> "$out/guest.err"
  done < variants.txt
done
python3 - "$out" <<'P' | tee "$out/times.md"
import sys, statistics as s
got = {}
for lane in ("native", "guest"):
    for l in open(f"{sys.argv[1]}/{lane}.times"):
        p = l.split()
        if len(p) == 3: got.setdefault(p[0], {}).setdefault(lane, []).append((float(p[1]), p[2]))
print("| start | native ms | guest ms | guest/native | status |\n|---|---|---|---|---|")
for k, v in got.items():
    f = lambda x: f"{s.median(a for a, _ in x):.1f} ({min(x)[0]:.1f}-{max(x)[0]:.1f})" if x else "-"
    n, g = v.get("native"), v.get("guest")
    print(f"| {k} | {f(n)} | {f(g)} | {s.median(a for a,_ in g)/s.median(a for a,_ in n):.1f} | {sorted({b for _, b in (n or []) + (g or [])})} |" if n and g else f"| {k} | {f(n)} | {f(g)} | | |")
P
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
echo "== instructions of the program itself, natively" | tee "$out/native.md"
while read -r name mode cmd; do
  sudo perf stat -x, -e instructions:u,cycles:u,task-clock,page-faults chroot "$RUNNER_TEMP/root" $cmd 2>&1 >/dev/null < /dev/null | awk -F, -v n="$name" '{printf "%s %s=%s ", (NR==1?n":":""), $3, $1} END {print ""}'
done < variants.txt | tee -a "$out/native.md"
for v in "node -e 0" "node --jitless --no-lazy --max-old-space-size=512 -e 0" "python3 -c pass"; do
  echo "== calls of $v"; sudo strace -f -c -o c.txt chroot "$RUNNER_TEMP/root" $v < /dev/null > /dev/null 2>&1; head -30 c.txt
done >> "$out/native.md"
nm -n $ish > nm.txt
cat > gadgets.py <<'P'
import sys, bisect, collections
syms = []
for l in open("nm.txt"):
    p = l.split()
    if len(p) == 3 and p[1] in "tTwW": syms.append((int(p[0], 16), p[2]))
addr = [a for a, _ in syms]; where = {}
for a, n in syms: where.setdefault(n, a)
own, group, total = collections.Counter(), collections.Counter(), 0
for l in sys.stdin:
    l = l.split()
    if not l: continue
    total += 1
    name = l[1] if len(l) > 1 else "?"
    dso = l[-1].strip("()")
    if dso.endswith("/ish") and "+0x" in name:
        base, off = name.rsplit("+0x", 1)
        if base in where:
            a = where[base] + int(off, 16)
            name = syms[bisect.bisect_right(addr, a) - 1][1]
        g = "gadgets" if name.startswith("gadget_") or name.startswith("fiber_") or "_taken" in name or "crosspage" in name or "handle_" in name else "other C"
        if name.startswith("gen") or "compile" in name or "prechain" in name or name in ("fiber_insert", "fiber_lookup"): g = "translator"
    else:
        name = name.rsplit("+0x", 1)[0]; g = "host kernel" if "kernel" in dso or dso == "[unknown]" else dso.rsplit("/", 1)[-1]
    own[(name, g)] += 1; group[g] += 1
print("samples", total)
for k, v in group.most_common(12): print(f"{100*v/total:6.2f}% {k}")
print("--")
for (k, g), v in own.most_common(90): print(f"{100*v/total:6.2f}% {k} [{g}]")
P
prof() { # NAME env... cmd
  local name=$1; shift
  perf record -q -F 4000 -g -o perf.data $ish -f "$fs" "$@" < /dev/null > /dev/null 2>> "$out/prof.err"
  { echo "== $name"; perf script -i perf.data -G -F ip,sym,symoff,dso 2>/dev/null | python3 gadgets.py
    echo "-- with what they call"; perf report -i perf.data --children -g none --sort symbol --dsos ish --stdio --percent-limit 0.8 2>/dev/null | grep -v '^#' | grep . | head -70
    echo "-- by thread"; perf report -i perf.data --no-children -g none --sort comm,tid --stdio 2>/dev/null | grep -v '^#' | grep . | head -12; } >> "$out/perf.txt"
}
rep() { echo "i=0; while [ \$i -lt $1 ]; do $2; i=\$((i+1)); done"; }
prof "node as today, 4 starts" /bin/sh -c "$(rep 4 'node -e 0')"
prof "node --jitless, 5 starts" /usr/bin/env ISH_NODE_NO_ARG_INJECTION=1 /bin/sh -c "$(rep 5 'node --jitless --max-old-space-size=512 -e 0')"
prof "python3, 20 starts" /bin/sh -c "$(rep 20 'python3 -c pass')"
for b in counters; do
  (cd new && CC=clang meson setup build-$b -Dguest_arch=arm64 --buildtype=release -Dc_args='-DISH_PROFILE_COUNTERS=1' > ../$b.log 2>&1 && ninja -C build-$b ish >> ../$b.log 2>&1) || tail -20 $b.log
done
count() { local name=$1; shift; echo "== $name"; rm -f c.out*; ISH_PROFILE_COUNTERS_FILE=$PWD/c.out timeout 200 new/build-counters/ish -f "$fs" "$@" < /dev/null > /dev/null 2>&1; cat c.out* ; ISH_ARM64_BLOCK_STATS=1 timeout 200 $ish -f "$fs" "$@" < /dev/null 2>&1 | grep ARM64_BLOCK_STATS; }
{ count "nothing" /bin/true; count "node as today" /usr/bin/node -e 0; count "node --jitless" /usr/bin/env ISH_NODE_NO_ARG_INJECTION=1 node --jitless --max-old-space-size=512 -e 0; count "python3" /usr/bin/python3 -c pass; } > "$out/counters.txt" 2>&1
for v in "node_today /usr/bin/node -e 0" "node_jitless /usr/bin/env ISH_NODE_NO_ARG_INJECTION=1 node --jitless --max-old-space-size=512 -e 0" "python /usr/bin/python3 -c pass" "true /bin/true"; do
  set -- $v; name=$1; shift
  strace -f -c -o c.txt $ish -f "$fs" "$@" < /dev/null > /dev/null 2>&1; echo "== host calls, $name"; head -25 c.txt
done > "$out/host-calls.txt"
exit 0
