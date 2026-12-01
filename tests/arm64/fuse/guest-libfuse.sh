# Guest side of "run.sh libfuse": builds and mounts libfuse example
# filesystems from /root/fx. Prepended with guest-common.sh by run.sh.
cd /root/fx || exit 1
build() {
    if gcc -Wall -O1 "$1.c" -o "$1" $(pkg-config fuse3 --cflags --libs) > "/tmp/build-$1.log" 2>&1; then
        res "build-$1" ok
    else
        res "build-$1" fail "$(tail -n 4 "/tmp/build-$1.log")"
        return 1
    fi
}
daemon_gone() {
    sleep 2
    if pgrep -x "$1" > /dev/null; then res "$1-daemon-exit" fail "still running"; else res "$1-daemon-exit" ok; fi
}

for p in hello hello_ll passthrough passthrough_ll; do build "$p"; done

# hello (high-level API)
mkdir -p /mnt/hello
if ./hello /mnt/hello > /tmp/hello.log 2>&1 && wait_mounted /mnt/hello 30; then
    res hello-mount ok
    [ "$(cat /mnt/hello/hello)" = "Hello World!" ] && res hello-read ok || res hello-read fail "$(cat /mnt/hello/hello 2>&1)"
    ls -l /mnt/hello > /tmp/ls.log 2>&1 && grep -q hello /tmp/ls.log && res hello-list ok || res hello-list fail "$(cat /tmp/ls.log)"
    echo x > /mnt/hello/new 2> /tmp/err.log && res hello-readonly-write fail "write succeeded" || res hello-readonly-write ok "$(cat /tmp/err.log)"
    unmount_check hello /mnt/hello
    daemon_gone hello
else
    res hello-mount fail "$(cat /tmp/hello.log)"
fi

# hello_ll (low-level API)
mkdir -p /mnt/hll
if ./hello_ll /mnt/hll > /tmp/hll.log 2>&1 && wait_mounted /mnt/hll 30; then
    res hello_ll-mount ok
    [ "$(cat /mnt/hll/hello)" = "Hello World!" ] && res hello_ll-read ok || res hello_ll-read fail "$(cat /mnt/hll/hello 2>&1)"
    stat /mnt/hll/missing > /dev/null 2>&1 && res hello_ll-enoent fail || res hello_ll-enoent ok
    unmount_check hello_ll /mnt/hll
    daemon_gone hello_ll
else
    res hello_ll-mount fail "$(cat /tmp/hll.log)"
fi

# passthrough (high-level API, mirrors /)
mkdir -p /mnt/pt /tmp/pt
if ./passthrough /mnt/pt > /tmp/pt.log 2>&1 && wait_mounted /mnt/pt 30; then
    res passthrough-mount ok
    [ "$(cat /mnt/pt/etc/alpine-release)" = "$(cat /etc/alpine-release)" ] && res passthrough-read ok || res passthrough-read fail
    echo "via passthrough" > /mnt/pt/tmp/pt/w.txt && [ "$(cat /tmp/pt/w.txt)" = "via passthrough" ] && res passthrough-write ok || res passthrough-write fail
    mkdir /mnt/pt/tmp/pt/d && mv /mnt/pt/tmp/pt/w.txt /mnt/pt/tmp/pt/d/w2.txt && [ -f /tmp/pt/d/w2.txt ] && res passthrough-rename ok || res passthrough-rename fail
    ln -s w2.txt /mnt/pt/tmp/pt/d/l && [ "$(readlink /tmp/pt/d/l)" = w2.txt ] && res passthrough-symlink ok || res passthrough-symlink fail
    chmod 600 /mnt/pt/tmp/pt/d/w2.txt && [ "$(stat -c %a /tmp/pt/d/w2.txt)" = 600 ] && res passthrough-chmod ok || res passthrough-chmod fail
    n=$(ls /mnt/pt/usr/bin | wc -l); m=$(ls /usr/bin | wc -l)
    [ "$n" = "$m" ] && res passthrough-readdir ok "$n entries" || res passthrough-readdir fail "$n vs $m"
    /mnt/pt/bin/busybox true && res passthrough-exec ok || res passthrough-exec fail
    rm -r /mnt/pt/tmp/pt/d && [ ! -e /tmp/pt/d ] && res passthrough-rm ok || res passthrough-rm fail
    unmount_check passthrough /mnt/pt
    daemon_gone passthrough
else
    res passthrough-mount fail "$(cat /tmp/pt.log)"
fi

# passthrough_ll (low-level API with its own inode table), in the foreground
# with its debug trace so that failures can be read
mkdir -p /mnt/pll
./passthrough_ll -d -o source=/tmp /mnt/pll > /tmp/pll.log 2>&1 &
if wait_mounted /mnt/pll 30; then
    res passthrough_ll-mount ok
    ls /mnt/pll > /tmp/pll-ls.log 2>&1 && res passthrough_ll-list ok || res passthrough_ll-list fail "$(cat /tmp/pll-ls.log)"
    (echo "via ll" > /mnt/pll/pt/ll.txt) 2> /tmp/e.log && [ "$(cat /tmp/pt/ll.txt)" = "via ll" ] && res passthrough_ll-write ok || \
        res passthrough_ll-write fail "$(cat /tmp/e.log)"
    v=$(cat /mnt/pll/pt/ll.txt 2>&1); [ "$v" = "via ll" ] && res passthrough_ll-read ok || res passthrough_ll-read fail "$v"
    rm /mnt/pll/pt/ll.txt 2> /tmp/e.log && res passthrough_ll-unlink ok || res passthrough_ll-unlink fail "$(cat /tmp/e.log)"
    unmount_check passthrough_ll /mnt/pll
    daemon_gone passthrough_ll
    grep -iE "error|unique: [0-9]+, error: -" /tmp/pll.log | head -n 12 | sed 's/^/pll-trace: /'
else
    res passthrough_ll-mount fail "$(tail -n 5 /tmp/pll.log)"
fi
