#!/usr/bin/env bash
# Build every sample inside the TermiOS guest: install the toolchain with apk,
# stage the tool directory and run ios-app-build under the interpreter. Each
# step is a separate ish process, timed on the host with its peak resident set
# size (all guest processes run inside that one host process).
#
# Usage: guest-run.sh ISH FAKEFS OUT
# Writes OUT/guest/ (outputs, times.tsv, apk.txt) and OUT/guest-host.tsv
# (step, exit status, host wall seconds, peak RSS in KiB). Needs GNU time.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tool="$(dirname "$here")"
ish="$(realpath "$1")"
fakefs="$(realpath "$2")"
out="$(mkdir -p "$3" && cd "$3" && pwd)"
samples="${SAMPLES:-Hello Lists Shapes Controls Game TodoWeb}"
mkdir -p "$out/guest"
printf 'step\tstatus\twall_seconds\tmax_rss_kib\n' > "$out/guest-host.tsv"

guest_path='export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root;'

run() {
    local label="$1" limit="$2" binds="$3"
    shift 3
    local status=0 start end rss
    start="$(date +%s.%N)"
    /usr/bin/time -v -o "$out/time-$label.txt" \
        timeout -k 10 "$limit" env ISH_BIND_MOUNTS="$binds" \
        "$ish" -f "$fakefs" /bin/sh -c "$guest_path $*" || status=$?
    end="$(date +%s.%N)"
    rss="$(sed -n 's/^[[:space:]]*Maximum resident set size (kbytes): //p' "$out/time-$label.txt")"
    printf '%s\t%s\t%s\t%s\n' "$label" "$status" \
        "$(awk -v a="$start" -v b="$end" 'BEGIN { printf "%.2f", b - a }')" "${rss:--}" >> "$out/guest-host.tsv"
    if [ "$status" -eq 124 ] || [ "$status" -eq 137 ]; then
        echo "step $label timed out after ${limit}s" >&2
    fi
    return "$status"
}

binds="/mnt/src=$tool:ro,/mnt/out=$out/guest:rw"
run setup 120 "" 'mkdir -p /mnt/src /mnt/out /work; test -s /etc/resolv.conf || echo "nameserver 1.1.1.1" > /etc/resolv.conf; cat /etc/alpine-release'
run baseline 120 "$binds" 'true'
run install 2400 "$binds" 'sh /mnt/src/ci/in-alpine.sh install /mnt/out'
run stage 600 "$binds" 'sh /mnt/src/ci/in-alpine.sh stage /mnt/src'

status=0
run cli-tests 2400 "$binds" 'sh /mnt/src/ci/in-alpine.sh cli-tests' || status=1
run header-cost 600 "$binds" 'sh /mnt/src/ci/in-alpine.sh header-cost /mnt/out' || status=1
for sample in $samples; do
    for step in "device clean" "simulator clean" "device edit"; do
        variant=${step% *} mode=${step#* }
        echo "::group::guest $sample $variant $mode"
        run "build-$sample-$variant-$mode" 2400 "$binds" \
            "sh /mnt/src/ci/in-alpine.sh build $sample $variant /mnt/out $mode" || status=1
        echo "::endgroup::"
    done
done
run build-Controls-device-j1 2400 "$binds" 'sh /mnt/src/ci/in-alpine.sh build Controls device /mnt/out j1' || status=1
cat "$out/guest-host.tsv"
exit "$status"
