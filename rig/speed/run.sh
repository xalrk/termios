#!/usr/bin/env bash
# run.sh OUT ROUNDS: times start.c natively and in both runtimes, by turns, then counts host calls and samples the new one.
set -u
out=$1 rounds=$2
mkdir -p "$out/calls"
guest() { local lane=$1; shift; timeout -k 5 600 "$lane/build-arm64-linux/ish" -f "$RUNNER_TEMP/$lane.fs" "$@" < /dev/null; }
native() { sudo timeout -k 5 600 chroot "$RUNNER_TEMP/root" "$@" < /dev/null; }
prepare='[ -e /proc/self ] || mount -t proc proc /proc; cd /speed/repo; git -c safe.directory=* status > /dev/null; chown -R 1000:1000 .git'
native /bin/sh -c "$prepare"
for lane in old new; do guest $lane /bin/sh -c "$prepare"; done
sleep 2
for lane in old new; do guest $lane /bin/sh -c "$prepare"; done
for ((r = 1; r <= rounds; r++)); do
  native /speed/start /speed/work > "$out/native.$r.txt" 2> "$out/native.$r.err" || echo "native round $r: $?"
  for lane in $([ $((r % 2)) = 0 ] && echo old new || echo new old); do
    guest $lane /speed/start /speed/work > "$out/$lane.$r.txt" 2> "$out/$lane.$r.err" || { echo "$lane round $r: $?"; tail -5 "$out/$lane.$r.err"; }
  done
done
for test in fork.50 exec_static.50 exec_dynamic.50 open_depth1.100 open_depth8.100 stat_depth1.100 stat_depth8.100 miss_depth1.100 miss_depth8.100 list_2000.1 create.100 unlink.100; do
  name=${test%.*} n=${test#*.}
  for lane in old new; do for w in some none; do
    timeout 120 strace -f -c -o "$out/calls/$lane.$test.$w" "$lane/build-arm64-linux/ish" -f "$RUNNER_TEMP/$lane.fs" /speed/start /speed/work "$name" "$([ $w = some ] && echo "$n" || echo 0)" < /dev/null > /dev/null 2>&1
  done; done
done
python3 rig/speed/table.py "$out" | tee "$out/table.md"
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
for test in fork.1000 fork_64M.100 exec_static.500 exec_dynamic.500 python3.10 stat_depth8.100000 open_depth1.50000 list_2000.20 create.10000 git_status.5; do
  perf record -q -F 2000 -g -o perf.data new/build-arm64-linux/ish -f "$RUNNER_TEMP/new.fs" /speed/start /speed/work "${test%.*}" "${test#*.}" < /dev/null > /dev/null 2>&1
  echo "== $test"; perf report -i perf.data --no-children -g none --sort dso,symbol --stdio --percent-limit 0.7 2>/dev/null | grep -v '^#' | grep . | head -45
  echo "-- with what they call"; perf report -i perf.data --children -g none --sort symbol --dsos ish --stdio --percent-limit 2 2>/dev/null | grep -v '^#' | grep . | head -40
done > "$out/perf.txt"
exit 0
