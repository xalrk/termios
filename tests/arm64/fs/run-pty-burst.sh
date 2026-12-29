#!/usr/bin/env bash
# A burst of input to a pty master while the reader switches modes
# (tests/arm64/fs/pty-burst.c), natively and then in the guest. Every line
# must arrive.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/pty-burst > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/pty-burst.c" -o "$TMP/pty-burst" -lutil || exit 1
tar -C "$TMP" -cf - pty-burst | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
for mode in raw bash; do
    if true; then
        timeout -k 3 300 setsid "$TMP/pty-burst" "$mode" > "$TMP/native-$mode.log" 2>&1 < /dev/null
        grep -qx pty-burst-ok "$TMP/native-$mode.log" || { cat "$TMP/native-$mode.log"; echo "pty-burst $mode: fails natively"; status=1; }
    fi
    rc=0
    timeout -k 3 900 "$ISH_BIN" -f "$ROOTFS" /tmp/pty-burst "$mode" > "$TMP/$mode.log" 2>&1 < /dev/null || rc=$?
    cat "$TMP/$mode.log"
    if [ "$rc" != 0 ] || ! grep -qx pty-burst-ok "$TMP/$mode.log"; then
        echo "pty-burst $mode: FAILED in the guest (exit $rc)"
        if grep -q "HOST CRASH" "$TMP/$mode.log" && command -v addr2line > /dev/null; then
            grep -o 'ish(+0x[0-9a-f]*)' "$TMP/$mode.log" | sed 's/ish(+\(0x[0-9a-f]*\))/\1/' |
                xargs addr2line -f -C -i -e "$ISH_BIN" | paste - - | sed 's/^/    /'
        fi
        status=1
    fi
done
[ "$status" = 0 ] && echo pty-burst-gate-ok
exit "$status"
