#!/usr/bin/env bash
# bench.sh OUT NAME...: runs every measurement for native and each build out of $BIN/NAME, round robin.
set -u
out=$1; shift
mkdir -p "$out"
reps=${REPS:-3} ms=${MS:-1000}
env_line='export LTPROOT=/opt/ltp PATH=/opt/ltp/testcases/bin:/usr/sbin:/usr/bin:/sbin:/bin KCONFIG_SKIP_CHECK=1 LTP_COLORIZE_OUTPUT=n TMPDIR=/tmp HOME=/root; [ -e /proc/self ] || mount -t proc proc /proc; [ -d /dev/shm ] || mkdir -m 1777 /dev/shm; cd /tmp;'
run() { # NAME SECONDS SCRIPT
  if [ "$1" = native ]; then
    sudo timeout -k 5 "$2" unshare -p -f --mount-proc="$ROOT_SRC/proc" chroot "$ROOT_SRC" /bin/bash -c "$env_line $3" < /dev/null
  else
    timeout -k 5 "$2" "$BIN/$1/ish" -f "$FAKEFS" /bin/bash -c "$env_line $3" < /dev/null
  fi
}
timed() { # NAME LABEL SECONDS SCRIPT
  [ -z "${ONLY:-}" ] || [ "$2" = "$ONLY" ] || return 0
  local start end rc
  start=$(date +%s%N); run "$1" "$3" "$4" > "$out/last.log" 2>&1; rc=$?; end=$(date +%s%N)
  echo "$1 $2 ms $(( (end - start) / 1000000 )) $rc" >> "$out/results.txt"
  [ $rc = 0 ] || { echo "== $1 $2 rc=$rc"; tail -5 "$out/last.log"; }
}
modes=${MODES:-"yield:1 yield:60 usleep0:60 mmap64k:1 mmap64k:60 mmap1m:1 mmap1m:60 mmap64m:1 mmap64m:60 mmap1g:1 mmap1g:60 touchone:1 touchone:60 touch256k:1 touch256k:60 touch16m:1 touch16m:4 touch16m:60 mutex:1 mutex:4 mutex:60 malloc:1 malloc:4 malloc:60 compute:1 compute:4 computemmap:4 protect:1 protect:60 dontneed:1 dontneed:60 thread:1 thread:32"}
for rep in $(seq "$reps"); do
  for name in "$@"; do
    timed "$name" mallocstress "${STRESS_LIMIT:-150}" 'mallocstress; rc=$?; exit $rc'
    timed "$name" cpuloop 60 'i=0; while [ $i -lt 300000 ]; do i=$((i+1)); done'
    timed "$name" spawn 90 'i=0; while [ $i -lt 300 ]; do /bin/true; i=$((i+1)); done'
    timed "$name" pipes 90 'i=0; while [ $i -lt 100 ]; do echo a | cat | cat > /dev/null; i=$((i+1)); done'
    timed "$name" copy 90 'dd if=/dev/zero of=big bs=1M count=300 2>/dev/null; cp big big2; cmp big big2; rm -f big big2'
    timed "$name" sort 90 'seq 200000 | sort -R --random-source=/bin/bash | sort -n | tail -1'
    list=; for m in $modes; do list="$list speed ${m%:*} ${m#*:} $ms;"; done
    run "$name" 200 "$list" 2>&1 | while read -r a b c; do echo "$name $a:$b ops $c"; done >> "$out/results.txt"
  done
done
