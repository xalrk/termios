#!/usr/bin/env bash
# The fakefs metadata cache against the database alone, in a guest fakefs.
# regress_fakefs_meta.c runs the same random sequence of metadata changes and
# checks twice per seed, once with ISH_FAKEFS_CACHE=0 and once with the cache,
# and the two transcripts must be equal; then its two-thread chmod/stat race
# runs with the cache. The host-linked half (two databases, three connections,
# rollbacks, threads) is host_fakefs_cache.c.
#
#   ISH_BIN=... ROOTFS=<fakefs> [GUEST_CC=musl-gcc] [SEEDS="1 2 3"] [STEPS=2000]
#   [RACE_ROUNDS=20000] [FIXTURE=<the program, built already>] run_fakefs_meta.sh
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ISH_BIN="${ISH_BIN:?set ISH_BIN}"
ROOTFS="${ROOTFS:?set ROOTFS to a fakefs}"
FIXTURE="${FIXTURE:-}"
GUEST_CC="${GUEST_CC:-$(command -v musl-gcc || true)}"
test -n "$FIXTURE" || test -n "$GUEST_CC" || { echo 'missing musl-gcc (set GUEST_CC)' >&2; exit 1; }
SEEDS="${SEEDS:-1 2 3}"
STEPS="${STEPS:-2000}"
RACE_ROUNDS="${RACE_ROUNDS:-20000}"
TIMEOUT_S="${TIMEOUT_S:-900}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
failed=0
# A directory of its own per run: a run that fails may leave files behind.
W="/tmp/fakefs-meta-$$-$RANDOM"

guest() { timeout -k 10 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" "$@" < /dev/null; }

mkdir -p "$TMP/bin"
if [ -n "$FIXTURE" ]; then
    cp "$FIXTURE" "$TMP/bin/regress_fakefs_meta" || exit 1
else
    "$GUEST_CC" -O1 -static -pthread -Wall "$HERE/regress_fakefs_meta.c" -o "$TMP/bin/regress_fakefs_meta" || exit 1
fi
tar -C "$TMP/bin" -cf - . | timeout -k 10 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" \
    /bin/sh -c "mkdir -p $W/bin && tar -xf - -C $W/bin"

for seed in $SEEDS; do
    for mode in off on; do
        status=0
        if [ "$mode" = off ]; then
            ISH_FAKEFS_CACHE=0 guest $W/bin/regress_fakefs_meta diff "$W/$mode-$seed" \
                "$seed" "$STEPS" > "$TMP/$mode-$seed.txt" 2> "$TMP/$mode-$seed.err" || status=$?
        else
            env -u ISH_FAKEFS_CACHE "$ISH_BIN" -f "$ROOTFS" $W/bin/regress_fakefs_meta diff \
                "$W/$mode-$seed" "$seed" "$STEPS" < /dev/null > "$TMP/$mode-$seed.txt" \
                2> "$TMP/$mode-$seed.err" || status=$?
        fi
        if [ "$status" != 0 ] || ! grep -Fxq fakefs-meta-diff-done "$TMP/$mode-$seed.txt"; then
            echo "FAIL diff seed $seed, cache $mode (exit $status)"
            tail -5 "$TMP/$mode-$seed.txt" "$TMP/$mode-$seed.err"
            failed=1
        fi
    done
    ops=$(grep -Ec '^[0-9]+ .* = 0$' "$TMP/off-$seed.txt")
    lines=$(wc -l < "$TMP/off-$seed.txt")
    if cmp -s "$TMP/off-$seed.txt" "$TMP/on-$seed.txt"; then
        echo "ok   diff seed $seed: $STEPS steps ($ops succeeded), $lines lines equal with and without the cache"
    else
        echo "FAIL diff seed $seed: transcripts differ"
        diff "$TMP/off-$seed.txt" "$TMP/on-$seed.txt" | head -40
        failed=1
    fi
done

status=0
env -u ISH_FAKEFS_CACHE "$ISH_BIN" -f "$ROOTFS" $W/bin/regress_fakefs_meta race $W/race \
    "$RACE_ROUNDS" < /dev/null > "$TMP/race.txt" 2>&1 || status=$?
cat "$TMP/race.txt"
if [ "$status" != 0 ] || ! grep -Fxq 'fakefs-meta-race: 0 failure(s)' "$TMP/race.txt"; then
    echo "FAIL race (exit $status)"
    failed=1
fi

# rm -rf trusts the types stat and readdir report; a type that does not match
# the host file leaves entries behind.
guest /bin/rm -rf "$W" > "$TMP/rm.txt" 2>&1 || true
if guest /bin/sh -c "test -e $W"; then
    echo "FAIL cleanup: rm -rf left entries"
    head -5 "$TMP/rm.txt"
    failed=1
fi
if [ "$failed" != 0 ]; then
    echo 'fakefs-meta: FAILED'
    exit 1
fi
echo 'fakefs-meta-ok'
