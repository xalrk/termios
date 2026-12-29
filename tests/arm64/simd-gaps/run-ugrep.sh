#!/usr/bin/env bash
# Guest regression for the AdvSIMD instructions that ugrep's NEON matcher
# uses (SQABS among them): installs Alpine's ugrep and GNU grep in a copy of
# the guest root and compares their output on a tree of this repository's
# sources. Needs network access in the guest for apk.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
ISH_BIN="${ISH_BIN:-$PROJECT/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT/alpine-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-900}"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
test -x "$ISH_BIN"; test -d "$ROOTFS"
root="$TMP/rootfs"
rm -rf "$root"
cp -a "$ROOTFS" "$root"
guest() { timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$root" "$@"; }

guest /bin/sh -c '
    command -v ugrep >/dev/null && grep -V 2>/dev/null | grep -q GNU && exit 0
    test -s /etc/resolv.conf || echo "nameserver 1.1.1.1" > /etc/resolv.conf
    apk add --no-cache ugrep grep >/dev/null || {
        sed -i "s|https://|http://|g" /etc/apk/repositories
        apk add --no-cache ugrep grep >/dev/null
    }' > "$TMP/apk.log" 2>&1 || { tail -n 20 "$TMP/apk.log"; echo "package install failed" >&2; exit 1; }

# The tree: interpreter, kernel and file system sources, plus edge files.
extra="$TMP/extra"
rm -rf "$extra"
mkdir -p "$extra"
printf 'Grüße ÄÖÜ\nSTRASSE straße\nnothing here\n' > "$extra/utf8.txt"
{ head -c 200000 /dev/zero | tr '\0' 'a'; printf 'needle-at-the-end\n'; } > "$extra/long.txt"
{ printf 'xyzzy\n'; head -c 4095 /dev/zero | tr '\0' 'b'; printf 'xyzzy\n'; head -c 65530 /dev/zero | tr '\0' 'c'; printf '\nxyzzy'; } > "$extra/edges.txt"
tar -C "$PROJECT" -cf - asbestos kernel fs emu util tests/arm64/simd-gaps/ugrep-guest.sh |
    guest /bin/sh -ec 'rm -rf /tmp/ugt && mkdir -p /tmp/ugt && tar -xf - -C /tmp/ugt'
tar -C "$TMP" -cf - extra | guest /bin/sh -ec 'tar -xf - -C /tmp/ugt'
guest /bin/sh -c 'mv /tmp/ugt/tests/arm64/simd-gaps/ugrep-guest.sh /tmp/ugrep-guest.sh && rm -rf /tmp/ugt/tests
    sh /tmp/ugrep-guest.sh /tmp/ugt' > "$TMP/guest.log" 2> "$TMP/guest.err" || true
cat "$TMP/guest.log"
if ! grep -q '^ugrep-cases-ok ' "$TMP/guest.log"; then
    grep -i 'illegal instruction' "$TMP/guest.err" | head -n 5 >&2 || true
    echo "ugrep regression failed" >&2
    exit 1
fi
echo 'ugrep-gate-ok'
