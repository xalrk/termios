#!/usr/bin/env bash
# profile.sh OUT: perf profiles of $PROF_BUILD, and the counters build's report when there is one.
set -u
out=$1; mkdir -p "$out"
for w in ${PROF:-}; do
  case $w in
    mallocstress) cmd='export PATH=/opt/ltp/testcases/bin:$PATH KCONFIG_SKIP_CHECK=1; [ -e /proc/self ] || mount -t proc proc /proc; mallocstress; rc=$?; exit $rc';;
    spawn) cmd='i=0; while [ $i -lt 600 ]; do /bin/true; i=$((i+1)); done';;
    *) cmd="speed ${w%:*} ${w#*:} 3000";;
  esac
  f="$out/${w/:/-}"
  if [ -x "$BIN/count/ish" ]; then
    ISH_PROFILE_COUNTERS_FILE="$f.count" timeout -k 5 150 "$BIN/count/ish" -f "$FAKEFS" /bin/bash -c "$cmd" < /dev/null > "$f.count.log" 2>&1
  fi
  for b in $PROF_BUILD; do
    timeout -k 5 100 perf record -q -g -F "${FREQ:-499}" -o /tmp/p.data -- "$BIN/$b/ish" -f "$FAKEFS" /bin/bash -c "$cmd" < /dev/null > "$f.$b.log" 2>&1
    { perf report --stdio --no-children --sort symbol -g none --percent-limit 0.4 -i /tmp/p.data 2>/dev/null
      echo "=== with callers"
      perf report --stdio --no-children --sort symbol -g caller,0.5,callee --max-stack 14 --percent-limit 1.5 -i /tmp/p.data 2>/dev/null | head -700; } > "$f.$b.txt"
    rm -f /tmp/p.data
  done
done
