#!/usr/bin/env bash
# Build and run the wrlock_t stress test on the host, optionally with a
# sanitizer (SANITIZE=thread or SANITIZE=address).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
CC="${CC:-clang}"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
san=()
if [ -n "${SANITIZE:-}" ]; then san=(-fsanitize="$SANITIZE" -fno-omit-frame-pointer -g); fi
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror -pthread "${san[@]}" -I"$PROJECT" \
    "$HERE/wrlock-stress.c" -o "$OUT/wrlock-stress"
for round in 1 2 3; do
    timeout -k 5 "${TIMEOUT_S:-300}" "$OUT/wrlock-stress" "${ITERATIONS:-20000}"
done
echo wrlock-stress-gate-ok
