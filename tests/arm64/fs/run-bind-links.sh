#!/usr/bin/env bash
# Host symbolic links inside a Files-folder (bind) mount must not lead guest
# file operations out of the folder (tests/arm64/fs/bind-links.c). The folder
# holds links to a file and a directory inside it, to "..", and to an absolute
# host path outside; a race swaps a directory with a link to the outside
# directory while the guest works below it. Afterwards the outside directory
# must be exactly as it was. Names may not cross the folder's edge, and with
# the folder's link left in data/ but no mount registered nothing below the
# mount point reaches the folder.
#
# The folder sits next to the rootfs, on the same host file system: a host
# rename across file systems fails by itself and would hide a missing check.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
RACE_S=${RACE_S:-6}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/bind-links.c" -o "$TMP/bind-links"
"${CC:-clang}" -O2 -Wall -Wextra -Werror "$HERE/bind-links-swap.c" -o "$TMP/bind-links-swap"

SHARE=$(mktemp -d "$(dirname "$ROOTFS")/bind-links.XXXXXX")
folder="$SHARE/folder" outside="$SHARE/outside"
cleanup() {
    rm -rf "$SHARE"
    [ -L "$ROOTFS/data/mnt/bl" ] && rm -f "$ROOTFS/data/mnt/bl"
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/bind-links || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
mkdir -p "$folder/inside/dir" "$folder/swap" "$outside"
printf inside > "$folder/inside/file.txt"
printf inner > "$folder/inside/dir/inner.txt"
printf inside > "$folder/swap/file.txt"
printf SECRET-OUTSIDE > "$outside/file.txt"
printf SECRET-OUTSIDE > "$outside/secret.txt"
ln -s inside/file.txt "$folder/link_file"
ln -s inside/dir "$folder/link_dir"
ln -s .. "$folder/link_up"
ln -s "$outside" "$folder/link_abs"
ln -s "$outside" "$folder/swap_alt"
ln -s "$outside/secret.txt" "$folder/link_secret"
if [ "$(stat -c %d "$folder")" != "$(stat -c %d "$ROOTFS/data")" ]; then
    echo "bind-links: the folder and the rootfs are on different file systems"
    exit 1
fi
snapshot() { (cd "$outside" && find . -printf '%p %s %m %T@\n' | sort && cat file.txt secret.txt); }
snapshot > "$TMP/outside.before"

tar -C "$TMP" -cf - bind-links | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
export ISH_BIND_MOUNTS="/mnt/bl=$folder:rw"
timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/bind-links > "$TMP/static.log" 2>&1 || status=$?
cat "$TMP/static.log"
grep -qx bind-links-ok "$TMP/static.log" || { echo "bind-links: static cases FAILED (exit $status)"; status=1; }

"$TMP/bind-links-swap" "$folder" swap swap_alt $((RACE_S + 2)) > "$TMP/swap.log" 2>&1 &
swapper=$!
race=0
timeout -k 3 300 "$ISH_BIN" -f "$ROOTFS" /tmp/bind-links race "$RACE_S" > "$TMP/race.log" 2>&1 || race=$?
wait "$swapper" || true
cat "$TMP/race.log" "$TMP/swap.log"
grep -qx bind-links-ok "$TMP/race.log" || { echo "bind-links: race FAILED (exit $race)"; status=1; }

# The folder's link stays in data/ after the run; without the mount it must
# lead nowhere.
unset ISH_BIND_MOUNTS
unreg=0
timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/bind-links unregistered > "$TMP/unreg.log" 2>&1 || unreg=$?
cat "$TMP/unreg.log"
grep -qx bind-links-ok "$TMP/unreg.log" || { echo "bind-links: unregistered mount FAILED (exit $unreg)"; status=1; }
if [ "$(cat "$folder/inside/file.txt" 2>/dev/null)" != inside ]; then
    echo "bind-links: the folder's file CHANGED through the unregistered mount point"
    status=1
fi

snapshot > "$TMP/outside.after"
if ! diff -u "$TMP/outside.before" "$TMP/outside.after"; then
    echo "bind-links: the directory outside the folder CHANGED"
    status=1
fi
[ "$status" = 0 ] && echo bind-links-gate-ok
exit "$status"
