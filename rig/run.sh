#!/usr/bin/env bash
# run.sh native|guest SHARD SHARDS OUTDIR: run this shard's tests, one log per test.
set -u
lane=$1 shard=$2 shards=$3 out=$4
mkdir -p "$out"
mapfile -t tests < <(python3 rig/list.py "$ROOT_SRC/opt/ltp/runtest" "$shard" "$shards")
env_line='export LTPROOT=/opt/ltp PATH=/opt/ltp/testcases/bin:/usr/sbin:/usr/bin:/sbin:/bin KCONFIG_SKIP_CHECK=1 LTP_COLORIZE_OUTPUT=n LTP_TIMEOUT_MUL='"${MUL:-1}"' TMPDIR=/tmp LTP_SINGLE_FS_TYPE=tmpfs LTP_DEV_FS_TYPE=tmpfs LTP_DEV=/ltpdev LD_PRELOAD=/device.so HOME=/root; umask 022; [ -e /proc/self ] || mount -t proc proc /proc; [ -d /dev/shm ] || mkdir -m 1777 /dev/shm; cd /tmp;'
limit=${LIMIT:-75}
: > "$out/index.txt"
for entry in "${tests[@]}"; do
  tag=${entry%%$'\t'*} cmd=${entry#*$'\t'}
  log="$out/$tag.log"
  script="$env_line $cmd; rc=\$?; echo RC=\$rc; exit \$rc"
  start=$(date +%s%N)
  if [ "$lane" = native ]; then
    sudo timeout -k 5 "$limit" unshare -p -f --mount-proc="$ROOT_SRC/proc" chroot "$ROOT_SRC" /bin/sh -c "$script" < /dev/null > "$log" 2>&1
  else
    timeout -k 5 "$limit" "$ISH_BIN" -f "$FAKEFS" /bin/sh -c "$script" < /dev/null > "$log" 2>&1
  fi
  status=$?
  # Keep a runaway log small.
  if [ "$(stat -c %s "$log" 2>/dev/null || echo 0)" -gt 200000 ]; then
    { head -c 60000 "$log"; echo; echo '[cut]'; tail -c 60000 "$log"; } > "$log.cut"; mv "$log.cut" "$log"
  fi
  printf '%s\t%s\t%s\t%s\n' "$tag" "$status" "$(( ($(date +%s%N) - start) / 1000000 ))" "$cmd" >> "$out/index.txt"
done
