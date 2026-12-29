#!/bin/sh
# Runs inside the guest: compares Alpine's ugrep (NEON matching) with GNU grep
# on the tree given as $1. Prints one line per case and ugrep-cases-ok at the end.
set -u
T=$1
fail=0
n=0
check() {   # check NAME MIN-LINES SORT ARGS...: same output from both tools
    name=$1 min=$2 sort=$3
    shift 3
    n=$((n + 1))
    if [ "$sort" = sort ]; then
        ugrep "$@" 2>/tmp/ug.err | sort > /tmp/ug.out; u=$?
        grep "$@" 2>/tmp/gg.err | sort > /tmp/gg.out
    else
        ugrep "$@" > /tmp/ug.out 2>/tmp/ug.err; u=$?
        grep "$@" > /tmp/gg.out 2>/tmp/gg.err
    fi
    lines=$(wc -l < /tmp/gg.out)
    if ! cmp -s /tmp/ug.out /tmp/gg.out; then
        echo "FAIL $name (ugrep status $u)"; diff /tmp/gg.out /tmp/ug.out | head -n 10; head -n 5 /tmp/ug.err
        fail=1
    elif [ "$lines" -lt "$min" ]; then
        echo "FAIL $name: $lines lines, expected at least $min"; fail=1
    else
        echo "ok $name lines=$lines"
    fi
}
ugrep --version | head -n 1
check literal         5 sort -rn -I -E 'gen_interrupt' "$T"
check fixed           5 sort -rnF -I -e 'gen(state, (unsigned long)' "$T"
check fixed-multi     5 sort -rnF -I -e 'sqabs' -e 'SQNEG' -e 'fmaxnmp' "$T"
check icase           5 sort -rni -I -E 'gadget_SIMDX_INT|ldr Q0' "$T"
check class-repeat    5 sort -rn -I -E '0x[0-9a-f]{8}\)' "$T"
check word            5 sort -rnw -I -E 'insn' "$T"
check only-matching   5 sort -rno -I -E 'v[0-9]+\.(16b|8h|4s|2d)' "$T"
check files           2 sort -rl -I -E 'TODO|FIXME' "$T"
check count           1 sort -rc -I -E 'return 1;' "$T"
check anchored        5 sort -rn -I -E '^[[:space:]]+gret$' "$T"
check invert          5 keep -nv -E 'gadget' "$T/asbestos/guest-arm64/gadgets-aarch64/gadgets.h"
check context         5 keep -n -C2 -E 'fp_guest_enter' "$T/asbestos/guest-arm64/gadgets-aarch64/math.S"
check line-x          1 keep -nx -E '    gret' "$T/asbestos/guest-arm64/gadgets-aarch64/math.S"
check utf8-icase      2 keep -ni -E 'ÄÖÜ|straße' "$T/extra/utf8.txt"
check long-line       1 keep -c -E 'needle-at-the-end' "$T/extra/long.txt"
check edges           3 keep -n -F 'xyzzy' "$T/extra/edges.txt"
[ "$fail" = 0 ] && echo "ugrep-cases-ok cases=$n"
