#!/usr/bin/env bash
# Paired timing of the inotify hooks: the base build against this build with
# no watch, with a watch elsewhere on the same filesystem, and with a watch on
# the working directory. Runs alternate between builds to spread host noise.
#   bench.sh BASE_ISH CANDIDATE_ISH ROOTFS [PAIRS]
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BASE=$1 CAND=$2 ROOTFS=$3 PAIRS=${4:-3}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
"${GUEST_CC:-musl-gcc}" -O2 -static -Wall -Wextra -Werror "$HERE/bench.c" -o "$TMP/bench"
tar -C "$TMP" -cf - bench | "$CAND" -f "$ROOTFS" /bin/sh -c 'mkdir -p /tmp/fsn && tar -xf - -C /tmp/fsn'
for pair in $(seq 1 "$PAIRS"); do
    for side in base:none cand:none cand:other cand:here; do
        bin=$BASE; [ "${side%%:*}" = cand ] && bin=$CAND
        timeout 600 "$bin" -f "$ROOTFS" /tmp/fsn/bench /tmp "${side#*:}" |
            sed "s/^/$side /" >> "$TMP/results"
    done
done
"$TMP/bench" "$TMP" none | sed 's/^/native:none /' >> "$TMP/results"
# Median over pairs of each (side, workload).
python3 - "$TMP/results" <<'PY'
import collections, statistics, sys
runs = collections.defaultdict(list)
for line in open(sys.argv[1]):
    side, work, ns = line.split()[:3]
    runs[(work, side)].append(float(ns))
order = ["native:none", "base:none", "cand:none", "cand:other", "cand:here"]
for work in ["write", "read", "open", "stat", "create"]:
    base = statistics.median(runs[(work, "base:none")])
    for side in order:
        if (work, side) in runs:
            med = statistics.median(runs[(work, side)])
            rel = "" if side.startswith("native") else " (%+.1f%% vs base)" % (100 * (med - base) / base)
            print("%-7s %-11s %8.0f ns/op%s  runs: %s" % (work, side, med, rel,
                  " ".join("%.0f" % v for v in runs[(work, side)])))
PY
