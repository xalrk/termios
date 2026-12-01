#!/usr/bin/env bash
# Build every sample inside the Termios guest: install the toolchain with apk,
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
samples="${SAMPLES:-Hello Lists Shapes}"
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
for sample in $samples; do
    for variant in device simulator; do
        echo "::group::guest $sample $variant"
        run "build-$sample-$variant" 2400 "$binds" \
            "sh /mnt/src/ci/in-alpine.sh build $sample $variant /mnt/out" || status=1
        echo "::endgroup::"
    done
done
cat "$out/guest-host.tsv"
exit "$status"
