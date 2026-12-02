#!/usr/bin/env bash
# Host symbolic links inside a Files-folder (bind) mount must not lead guest
# file operations out of the folder (tests/arm64/fs/bind-links.c). The folder
# holds links to a file and a directory inside it, to "..", and to an absolute
# host path outside; a race swaps a directory with a link to the outside
# directory while the guest works below it. Afterwards the outside directory
# must be exactly as it was.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
RACE_S=${RACE_S:-6}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/bind-links.c" -o "$TMP/bind-links"
"${CC:-clang}" -O2 -Wall -Wextra -Werror "$HERE/bind-links-swap.c" -o "$TMP/bind-links-swap"

folder="$TMP/folder" outside="$TMP/outside"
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
snapshot() { (cd "$outside" && find . -printf '%p %s %m\n' | sort && cat file.txt secret.txt); }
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

snapshot > "$TMP/outside.after"
if ! diff -u "$TMP/outside.before" "$TMP/outside.after"; then
    echo "bind-links: the directory outside the folder CHANGED"
    status=1
fi
[ "$status" = 0 ] && echo bind-links-gate-ok
exit "$status"
