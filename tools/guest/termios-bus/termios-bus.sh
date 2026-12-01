#!/bin/sh
# Pure-shell host bus client for systems without the C termios-bus.
# Supports JSON calls only (docs/HOST_BUS.md):
#   termios-bus.sh list
#   termios-bus.sh call SERVICE METHOD [JSON]
# Needs printf, dd and od (BusyBox has them). Exit status as termios-bus:
# 0 success, 1 service error, 2 usage, 69 unavailable, 77 denied.
set -u
dev=${TERMIOS_BUS:-/dev/termios-bus}

usage() {
    echo "usage: termios-bus.sh list | call SERVICE METHOD [JSON]" >&2
    exit 2
}

# Emits a little-endian 32-bit value as raw bytes.
le32() {
    printf "\\$(printf %03o $(($1 & 255)))\\$(printf %03o $((($1 >> 8) & 255)))"
    printf "\\$(printf %03o $((($1 >> 16) & 255)))\\$(printf %03o $((($1 >> 24) & 255)))"
}

call() {
    svc=$1 method=$2 params=$3
    case "$svc$method" in
        *[!A-Za-z0-9._-]*) usage ;;
    esac
    [ -c "$dev" ] || { echo "termios-bus.sh: $dev is missing" >&2; exit 69; }
    len=$((${#svc} + ${#method} + 2 + ${#params}))
    exec 3<>"$dev" || exit 69
    # OPEN, flags CALL, channel 1, no timeout, then "svc\0method\0params".
    { printf '\001\001\001\000'; le32 1; le32 0; le32 "$len"
      printf '%s\000%s\000%s' "$svc" "$method" "$params"; } >&3
    while :; do
        set -- $(dd bs=16 count=1 <&3 2>/dev/null | od -An -tu1)
        [ $# -eq 16 ] || { echo "termios-bus.sh: short read" >&2; exit 1; }
        type=$2 flags=$3 chan=$5
        plen=$(($13 + ($14 << 8) + ($15 << 16) + ($16 << 24)))
        payload=
        [ "$plen" -gt 0 ] && payload=$(dd bs="$plen" count=1 <&3 2>/dev/null)
        # Wait for the frame that ends channel 1 (END flag 8).
        [ "$chan" -eq 1 ] && [ $((flags & 8)) -ne 0 ] || continue
        exec 3>&-
        if [ "$type" -eq 4 ]; then
            printf '%s\n' "$payload"
            exit 0
        fi
        printf 'termios-bus.sh: %s\n' "$payload" >&2
        case "$payload" in
            *'"errno":13'*) exit 77 ;;
            *'"errno":2,'*) exit 69 ;;
        esac
        exit 1
    done
}

[ $# -ge 1 ] || usage
case "$1" in
    list) [ $# -eq 1 ] || usage; call bus list "" ;;
    call) [ $# -eq 3 ] || [ $# -eq 4 ] || usage; call "$2" "$3" "${4:-}" ;;
    *) usage ;;
esac
