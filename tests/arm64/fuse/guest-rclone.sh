# Guest side of "run.sh rclone": rclone mount with the local backend.
# Prepended with guest-common.sh by run.sh.
t0=$(date +%s)
if rclone version > /tmp/rv.log 2>&1; then
    res version ok "$(( $(date +%s) - t0 ))s $(head -n 1 /tmp/rv.log)"
else
    res version fail "$(( $(date +%s) - t0 ))s $(tail -n 5 /tmp/rv.log)"
    exit 1
fi
mkdir -p /tmp/rsrc /mnt/rclone
echo "from rclone source" > /tmp/rsrc/a.txt
try_mount() {
    cmd=$1
    t0=$(date +%s)
    rclone "$cmd" /tmp/rsrc /mnt/rclone --vfs-cache-mode off --log-file "/tmp/rclone-$cmd.log" --log-level INFO &
    pid=$!
    if wait_mounted /mnt/rclone 900; then
        res "$cmd-mount" ok "$(( $(date +%s) - t0 ))s"
        ls /mnt/rclone | grep -q a.txt && res "$cmd-list" ok || res "$cmd-list" fail
        [ "$(cat /mnt/rclone/a.txt)" = "from rclone source" ] && res "$cmd-read" ok || res "$cmd-read" fail
        echo written > /mnt/rclone/b.txt && sleep 1 && [ "$(cat /tmp/rsrc/b.txt)" = written ] && res "$cmd-write" ok || res "$cmd-write" fail
        unmount_check "$cmd" /mnt/rclone
        sleep 3
        kill "$pid" 2> /dev/null
        return 0
    fi
    res "$cmd-mount" fail "after $(( $(date +%s) - t0 ))s: $(tail -n 8 /tmp/rclone-$cmd.log)"
    kill "$pid" 2> /dev/null
    return 1
}
try_mount mount || try_mount mount2
