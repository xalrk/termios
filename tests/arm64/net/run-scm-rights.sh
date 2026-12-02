#!/usr/bin/env bash
# Descriptors passed over Unix sockets (tests/arm64/net/scm-rights.c),
# natively and in the guest, case by case, so that a case that ends the
# emulator shows which one it was.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -rf /tmp/scm-rights /tmp/scm-rights.d > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/scm-rights.c" -o "$TMP/scm-rights" || exit 1
status=0
mkdir -p "$TMP/native"
timeout -k 3 300 "$TMP/scm-rights" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx scm-rights-ok "$TMP/native.log" || { echo "scm-rights: fails natively"; status=1; }
tar -C "$TMP" -cf - scm-rights | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/mkdir -p /tmp/scm-rights.d
for c in stream dgram seqpacket accepted dgram-named child peek ctrunc sender-closed \
        in-flight-socket self memfd limit full cycles in-flight-limit close-race; do
    rc=0
    timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /usr/bin/env SCM_RIGHTS_GUEST=1 /tmp/scm-rights /tmp/scm-rights.d "$c" > "$TMP/guest-$c.log" 2>&1 < /dev/null || rc=$?
    cat "$TMP/guest-$c.log"
    if [ "$rc" != 0 ] || ! grep -qx scm-rights-ok "$TMP/guest-$c.log"; then
        echo "scm-rights $c: FAILED in the guest (exit $rc)"
        status=1
    fi
done
[ "$status" = 0 ] && echo scm-rights-gate-ok
exit "$status"
