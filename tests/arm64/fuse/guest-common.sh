# Shared helpers for the guest-side FUSE scripts (BusyBox sh).
res() { name=$1; status=$2; shift 2; echo "RESULT $name $status $(echo "$*" | tr '\n' ' ')"; }
mounted() { grep -q " $1 " /proc/mounts; }
wait_mounted() {
    i=0
    while [ "$i" -lt "${2:-60}" ]; do
        mounted "$1" && return 0
        sleep 1
        i=$((i + 1))
    done
    return 1
}
# unmount_check <name> <mountpoint>: fusermount3 first, plain umount as fallback
unmount_check() {
    if fusermount3 -u "$2" > /tmp/umount.log 2>&1; then
        res "$1-umount" ok "fusermount3 -u"
    elif umount "$2" >> /tmp/umount.log 2>&1; then
        res "$1-umount" ok "umount (fusermount3 failed: $(cat /tmp/umount.log))"
    else
        res "$1-umount" fail "$(cat /tmp/umount.log)"
    fi
}
