#!/usr/bin/env bash
# hang.sh OUT: runs $HANG_PROG over and over in four lanes with each build; a run that takes over 20 s has its threads dumped.
out=$1; mkdir -p "$out"
ns=${HANG_RUNS:-60}
sudo apt-get install -y --no-install-recommends musl-tools > /dev/null
musl-gcc -static -O2 -w -o "$HANG_PROG" "$RUNNER_TEMP/src-new/tests/regress/$HANG_PROG.c" -pthread
lane() { # BUILD LANE
  local fs="$RUNNER_TEMP/fs-$2" i start pid
  for i in $(seq "$ns"); do
    start=$(date +%s%N)
    "$BIN/$1/ish" -f "$fs" /tmp/$HANG_PROG > "$out/$1.$2.log" 2>&1 < /dev/null & pid=$!
    for t in $(seq 200); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
    if kill -0 $pid 2>/dev/null; then
      echo "$1 lane $2 run $i HANG" >> "$out/hangs.txt"
      sudo gdb -p $pid -batch -ex 'set pagination off' -ex 'thread apply all bt 14' > "$out/$1.$2.$i.bt" 2>&1
      cp "$out/$1.$2.log" "$out/$1.$2.$i.out"
      kill -9 $pid
    fi
    wait $pid; echo "$1 $2 $i rc=$? $(( ($(date +%s%N) - start) / 1000000 ))" >> "$out/runs.txt"
  done
}
for l in 1 2 3 4; do
  cp -r "$FAKEFS" "$RUNNER_TEMP/fs-$l"
  "$BIN/new/ish" -f "$RUNNER_TEMP/fs-$l" /bin/sh -c "cat > /tmp/$HANG_PROG; chmod 755 /tmp/$HANG_PROG" < "$HANG_PROG"
done
for b in new base; do for l in 1 2 3 4; do lane $b $l & done; wait; done
cat "$out/hangs.txt" 2>/dev/null; awk '{k=$1" "$4; n[k]++; s[k]+=$5; if ($5>m[k]) m[k]=$5} END {for (k in n) print k, n[k], "runs, mean", s[k]/n[k], "ms, longest", m[k]}' "$out/runs.txt"
