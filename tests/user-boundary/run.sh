#!/usr/bin/env bash
# The ordinary user as a security boundary: an Alpine guest on a fakefs (the
# minirootfs the app ships), the fixtures of this folder built as static musl
# programs, and guest.sh run as root in it. guest.sh drops to uid 1000 for
# each attack and checks that root's files, mounts, memory and boot-time
# commands stay out of reach, and that ordinary work keeps working.
#
#   ISH_BIN=build-arm64-linux/ish [GUEST_CC=musl-gcc] [SRC=tree] [NATIVE=1] run.sh
#
# SRC is the tree whose guest scripts are tested (default: this one), so the
# same checks can run against an older runtime and scripts. NATIVE=1 also
# runs attacks.c natively as root (sudo): the host kernel as the oracle for
# the expected answers. WORK=1 then runs work.sh (needs the network):
# ordinary work as root and as the user. Exits non-zero when any check fails.
# PREPARE=dir only builds the fixtures, into dir; FIXTURES=dir uses them (on a
# Mac, which cannot build them).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../.." && pwd)
SRC=${SRC:-$PROJECT}
fixtures="attacks raised raise-mem raise-race raise-share runas race"
build_fixtures() {
    for f in $fixtures; do
        "$GUEST_CC" -O1 -static -Wall -Wextra -Werror -Wno-unused-function "$HERE/$f.c" -o "$1/$f"
    done
}
GUEST_CC=${GUEST_CC:-$(command -v musl-gcc || true)}
FIXTURES=${FIXTURES:-}
test -n "$FIXTURES" || test -n "$GUEST_CC" || { echo 'missing musl-gcc (set GUEST_CC)' >&2; exit 2; }
if [ -n "${PREPARE:-}" ]; then
    mkdir -p "$PREPARE"
    build_fixtures "$PREPARE"
    exit
fi
ISH_BIN=${ISH_BIN:?set ISH_BIN to the command-line runtime}
FAKEFSIFY=${FAKEFSIFY:-$(dirname "$ISH_BIN")/tools/fakefsify}
TIMEOUT_S=${TIMEOUT_S:-600}
test -x "$ISH_BIN" || { echo "missing $ISH_BIN" >&2; exit 2; }
test -x "$FAKEFSIFY" || { echo "missing $FAKEFSIFY" >&2; exit 2; }
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# The minirootfs pinned for the app, checked against its pinned hash.
if [ -z "${ROOTFS_ARCHIVE:-}" ]; then
    conf=$PROJECT/app/GuestARM64.xcconfig
    url=$(sed -n 's/^ROOTFS_URL = //p' "$conf")
    sha=$(sed -n 's/^ROOTFS_SHA256 = //p' "$conf")
    ROOTFS_ARCHIVE=$TMP/minirootfs.tar.gz
    curl --fail --location --retry 3 --silent --show-error --output "$ROOTFS_ARCHIVE" "https://$url"
    echo "$sha  $ROOTFS_ARCHIVE" | sha256sum -c - >/dev/null
fi
"$FAKEFSIFY" "$ROOTFS_ARCHIVE" "$TMP/rootfs" >/dev/null

stage=$TMP/stage
mkdir -p "$stage/ub/bin" "$stage/ub/src/tools" "$stage/ub/src/app/RootfsPatch.bundle/files/etc/profile.d"
if [ -n "$FIXTURES" ]; then
    for f in $fixtures; do cp "$FIXTURES/$f" "$stage/ub/bin/"; done
else
    build_fixtures "$stage/ub/bin"
fi
cp "$HERE/guest.sh" "$HERE/work.sh" "$stage/ub/"
cp -R "$SRC/tools/setup" "$SRC/tools/keep" "$SRC/tools/guest" "$SRC/tools/inbound" "$stage/ub/src/tools/"
cp "$SRC/app/RootfsPatch.bundle/files/etc/profile.d/termios-terminal.sh" \
    "$stage/ub/src/app/RootfsPatch.bundle/files/etc/profile.d/"

guest() { timeout -k 10 "$TIMEOUT_S" "$ISH_BIN" -f "$TMP/rootfs" "$@"; }
tar -C "$stage" -cf - ub | guest /bin/sh -c 'tar -xf - -C /'

status=0
guest /bin/sh /ub/guest.sh < /dev/null 2>&1 | tee "$TMP/guest.log" || true
grep -Fxq 'user-boundary: 0 failure(s)' "$TMP/guest.log" || status=1

if [ "${WORK:-0}" = 1 ]; then
    echo '--- ordinary work as root and as the user'
    timeout -k 10 "${WORK_TIMEOUT_S:-2400}" "$ISH_BIN" -f "$TMP/rootfs" /bin/sh /ub/work.sh < /dev/null 2>&1 |
        tee "$TMP/work.log" || true
    grep -Fxq 'work: 0 failure(s)' "$TMP/work.log" || status=1
fi

if [ "${NATIVE:-0}" = 1 ]; then
    echo '--- attacks.c natively (the host kernel as the oracle)'
    "${CC:-cc}" -O1 -static -Wall -Wno-unused-function "$HERE/attacks.c" -o "$TMP/attacks-native"
    "${CC:-cc}" -O1 -static -Wall -Wno-unused-function "$HERE/raised.c" -o "$TMP/raised-native"
    sudo rm -rf /tmp/ub
    sudo mkdir -m 1777 /tmp/ub
    sudo install -o 0 -g 0 -m 4755 "$TMP/raised-native" /tmp/ub/suid
    if ! sudo "$TMP/attacks-native"; then
        echo 'native: some expectations differ from the host kernel'
        status=1
    fi
    sudo umount /tmp/ub/mnt /tmp/ub/nosuid /tmp/ub/noexec 2>/dev/null || true
    sudo rm -rf /tmp/ub /etc/ub-victim
fi
exit "$status"
