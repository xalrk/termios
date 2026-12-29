#!/usr/bin/env bash
# Compare the native Alpine build outputs with the outputs built in the guest.
# Usage: compare.sh NATIVE_OUT GUEST_OUT
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
native="$1"
guest="$2"
samples="${SAMPLES:-Hello Lists Shapes Controls Game TodoWeb}"
differ=0

for sample in $samples; do
    for variant in device simulator; do
        a="$native/$sample/$variant"
        b="$guest/$sample/$variant"
        if [ ! -d "$a/Payload" ] || [ ! -d "$b/Payload" ]; then
            echo "$sample $variant: missing output (native: $([ -d "$a/Payload" ] && echo yes || echo no), guest: $([ -d "$b/Payload" ] && echo yes || echo no))"
            differ=1
            continue
        fi
        for rel in $(cd "$a" && find obj Payload -type f | LC_ALL=C sort); do
            if cmp -s "$a/$rel" "$b/$rel"; then
                echo "$sample $variant: identical $rel $(sha256sum < "$a/$rel" | cut -c1-16)"
            else
                echo "$sample $variant: DIFFERENT $rel"
                differ=1
            fi
        done
        exe="Payload/$sample.app/$sample"
        if ! cmp -s "$a/$exe" "$b/$exe"; then
            python3 -I "$here/../lib/macho_check.py" --compare "$a/$exe" "$b/$exe"
        fi
    done
done
exit "$differ"
