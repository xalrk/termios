#!/usr/bin/env bash
# flock error values natively and under the emulator, compared byte for byte.
# Also runs the same check through the guest's Python when it has one.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/flock-nb.c" -o "$TMP/flock-nb"
timeout -k 3 "$TIMEOUT_S" "$TMP/flock-nb" "$TMP/native.lock" > "$TMP/native.log"
grep -qx flock-nb-ok "$TMP/native.log"
tar -C "$TMP" -cf - flock-nb | timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
# The lock file lives on the guest filesystem (fakefs here).
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/flock-nb /root/flock-nb.lock > "$TMP/guest.log" 2> "$TMP/guest.err" || true
if ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    diff "$TMP/native.log" "$TMP/guest.log" || true
    exit 1
fi
if timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -c 'command -v python3' >/dev/null 2>&1; then
    timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -c "python3 -c '
import errno, fcntl, os
a = os.open(\"/root/flock-py.lock\", os.O_RDWR | os.O_CREAT)
fcntl.flock(a, fcntl.LOCK_EX)
b = os.open(\"/root/flock-py.lock\", os.O_RDWR)
try:
    fcntl.flock(b, fcntl.LOCK_EX | fcntl.LOCK_NB)
    print(\"flock-py: no error\")
except OSError as e:
    print(\"flock-py:\", errno.errorcode[e.errno])
os.unlink(\"/root/flock-py.lock\")
'" > "$TMP/python.log" 2>/dev/null || true
    grep -qx 'flock-py: EAGAIN' "$TMP/python.log" || { cat "$TMP/python.log"; exit 1; }
    echo "python flock: EAGAIN"
fi
echo flock-nb-gate-ok
