#!/usr/bin/env bash
# Runs every SIMD and FP data-processing encoding (bits 27:25 = 111, Rd = 16,
# Rn = 17, all other fields) natively and in the guest, and compares the
# results of every encoding that the real CPU accepts:
# - an encoding both run must give the same Vd, X16 and NZCV (FPSR is only
#   reported: several older gadgets do not raise FP exception flags);
# - an encoding the guest rejects must belong to an extension that the guest
#   is not offered (FP16, dot product, RDM, crypto, ...), checked with objdump.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT/alpine-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-600}"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
test "$(uname -m)" = aarch64
test -x "$ISH_BIN"; test -d "$ROOTFS"

"$CC" -O2 -Wall -Wextra -Werror "$HERE/gen-stubs.c" -o "$TMP/gen-stubs"
build() {   # build NAME: sweep binary from $TMP/NAME.S
    "$CC" -O2 -static -Wall -Wextra -Werror "$HERE/sweep.c" "$HERE/sweep-harness.S" "$TMP/$1.S" -o "$TMP/$1"
}
"$TMP/gen-stubs" all > "$TMP/all.S"
build all
timeout -k 5 "$TIMEOUT_S" "$TMP/all" > "$TMP/native-all.txt"
grep -v ' ILL' "$TMP/native-all.txt" | cut -d' ' -f1 > "$TMP/valid.txt"
"$TMP/gen-stubs" list < "$TMP/valid.txt" > "$TMP/valid.S"
build valid
timeout -k 5 "$TIMEOUT_S" "$TMP/valid" > "$TMP/native.txt"

tar -C "$TMP" -cf - valid | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    'mkdir -p /tmp/simd-sweep && tar -xf - -C /tmp/simd-sweep'
timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/simd-sweep/valid > "$TMP/guest.txt" 2> "$TMP/guest.err"
test "$(wc -l < "$TMP/guest.txt")" = "$(wc -l < "$TMP/native.txt")"

# Per encoding: same, fpsr (only FPSR differs), ill (guest rejects) or diff.
paste -d'|' "$TMP/native.txt" "$TMP/guest.txt" | awk -F'|' '
    function strip(s,   n, t, i, r) {    # drop the FPSR field of every result
        n = split(s, t, " "); r = t[1]
        for (i = 2; i <= n; i++) { sub(/:[0-9a-f]+:[0-9a-f]+$/, ":" substr(t[i], match(t[i], /:[0-9a-f]+$/) + 1), t[i]); r = r " " t[i] }
        return r
    }
    $1 == $2 { print substr($1, 1, 8), "same"; next }
    $2 ~ / ILL/ { print substr($1, 1, 8), "ill"; next }
    strip($1) == strip($2) { print substr($1, 1, 8), "fpsr"; next }
    { print substr($1, 1, 8), "diff" }' > "$TMP/verdict.txt"
count() { awk -v v="$1" '$2 == v' "$TMP/verdict.txt" | wc -l; }
echo "simd-sweep: native encodings=$(wc -l < "$TMP/valid.txt") same=$(count same)" \
    "fpsr-only=$(count fpsr) guest-undefined=$(count ill) different=$(count diff)"
fail=0
if [ "$(count diff)" != 0 ]; then
    echo "encodings with different results (native | guest):"
    awk '$2 == "diff" {print $1}' "$TMP/verdict.txt" | head -n 40 | while read -r e; do
        grep -m1 "^$e" "$TMP/native.txt"; grep -m1 "^$e" "$TMP/guest.txt"
    done
    fail=1
fi

# Classify the encodings the guest rejects by mnemonic.
if command -v objdump > /dev/null && [ "$(count ill)" != 0 ]; then
    awk '$2 == "ill" {print $1}' "$TMP/verdict.txt" | while read -r e; do
        printf "\\x${e:6:2}\\x${e:4:2}\\x${e:2:2}\\x${e:0:2}"
    done > "$TMP/ill.bin"
    objdump -D -b binary -m aarch64 "$TMP/ill.bin" | awk -F'\t' '/^ +[0-9a-f]+:\t/ {
        m = $3; o = $4
        if (m ~ /^(sqrdmlah|sqrdmlsh)$/) x = "rdm"
        else if (m ~ /^(usdot|sudot|smmla|ummla|usmmla)$/) x = "i8mm"
        else if (m ~ /^(sdot|udot)$/) x = "dotprod"
        else if (m ~ /^bf/) x = "bf16"
        else if (m ~ /^(aes|sha|sm3|sm4)/ || m ~ /^(eor3|bcax|rax1|xar)$/ || (m ~ /^pmull2?$/ && o ~ /\.1q/)) x = "crypto"
        else if (m ~ /^(fcmla|fcadd)$/) x = "fcma"
        else if (m == "fjcvtzs") x = "jscvt"
        else if (m ~ /^frint(32|64)/) x = "frintts"
        else if (m ~ /^(fmlal|fmlal2|fmlsl|fmlsl2)$/) x = "fhm"
        else if ((m ~ /^f/ || m ~ /^[su]cvtf$/) && m !~ /^fcvt[ln]?2?$/ &&
                 (o ~ /(^|[ ,])h[0-9]/ || o ~ /\.[248]h/ || o ~ /\.h\[/)) x = "fp16"
        else x = "BASE " m " " o
        print x }' | sort | uniq -c | sort -rn > "$TMP/ill-classes.txt"
    echo "guest-undefined encodings by extension:"
    sed 's/^/  /' "$TMP/ill-classes.txt" | head -n 40
    if grep -q ' BASE ' "$TMP/ill-classes.txt"; then
        echo "base AdvSIMD/FP encodings undefined in the guest" >&2
        fail=1
    fi
fi
[ "$fail" = 0 ]
echo 'simd-sweep-gate-ok'
