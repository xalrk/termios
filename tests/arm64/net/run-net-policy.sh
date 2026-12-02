#!/usr/bin/env bash
# The guest network policy (fs/net_policy.h): the classifier alone, natively,
# then the socket layer in the guest.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/net-policy > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -Wall -Wextra -Werror -I"$PROJECT" "$HERE/net-policy-unit.c" -o "$TMP/net-policy-unit"
"$TMP/net-policy-unit"
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/net-policy.c" -o "$TMP/net-policy"
tar -C "$TMP" -cf - net-policy | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/net-policy > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx net-policy-ok "$TMP/guest.log"; then
    echo "net-policy: FAILED in the guest (exit $status)"
    exit 1
fi
