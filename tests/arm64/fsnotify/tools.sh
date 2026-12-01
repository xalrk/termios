#!/bin/sh
# Real file-watching tools as acceptance tests. POSIX sh: runs inside the
# Alpine guest (BusyBox ash) and natively on the runner.
#
#   tools.sh WORKDIR TOOL...
#
# TOOL is one of inotifyd, inotifywait, node, python, entr. For each tool a
# watcher is started on a fresh directory, then a file is created, modified,
# renamed and deleted; each change must show up in the watcher's output within
# TOOL_TIMEOUT seconds. Prints one result line per tool and exits non-zero if
# any expected detection is missing.
set -u
W=$1
shift
TIMEOUT=${TOOL_TIMEOUT:-30}
READY_TIMEOUT=${TOOL_READY_TIMEOUT:-120}
status=0

now() { date +%s; }

# wait_for LOG PATTERN SECONDS: 0 when a line of LOG matches PATTERN (grep -E)
wait_for() {
    end=$(( $(now) + $3 ))
    while [ "$(now)" -le "$end" ]; do
        grep -Eq "$2" "$1" 2>/dev/null && return 0
        sleep 0.2 2>/dev/null || sleep 1
    done
    return 1
}

count() { grep -Ec "$2" "$1" 2>/dev/null || true; }

# expect NAME PATTERN COMMAND...: runs COMMAND, then waits until one more line
# of $log matches PATTERN than before, and records how long that took.
expect() {
    name=$1 pattern=$2
    shift 2
    before=$(count "$log" "$pattern")
    "$@"
    start=$(now)
    end=$(( start + TIMEOUT ))
    while [ "$(count "$log" "$pattern")" -le "$before" ]; do
        if [ "$(now)" -gt "$end" ]; then
            result="$result $name=MISSING"
            failed=1
            return
        fi
        sleep 0.2 2>/dev/null || sleep 1
    done
    result="$result $name=ok($(( $(now) - start ))s)"
}

write() { echo "$2" > "$1"; }
append() { echo "$2" >> "$1"; }

python_watcher() {
    cat <<'EOF'
import ctypes, os, struct, sys
libc = ctypes.CDLL(None, use_errno=True)
fd = libc.inotify_init1(0)
names = {0x2: "MODIFY", 0x40: "MOVED_FROM", 0x80: "MOVED_TO", 0x100: "CREATE", 0x200: "DELETE"}
wd = libc.inotify_add_watch(fd, sys.argv[1].encode(), sum(names))
if fd < 0 or wd < 0:
    print("inotify failed", ctypes.get_errno(), flush=True)
    sys.exit(1)
print("ready", flush=True)
while True:
    buf = os.read(fd, 4096)
    off = 0
    while off < len(buf):
        _, mask, _, length = struct.unpack_from("iIII", buf, off)
        name = buf[off + 16:off + 16 + length].rstrip(b"\0").decode()
        for bit, label in names.items():
            if mask & bit:
                print(label, name, flush=True)
        off += 16 + length
EOF
}

node_watcher() {
    cat <<'EOF'
const fs = require("fs");
fs.watch(process.argv[2], (event, name) => console.log(event, name));
console.log("ready");
EOF
}

run_tool() {
    tool=$1
    dir=$W/$tool
    log=$W/$tool.log
    rm -rf "$dir"
    mkdir -p "$dir"
    : > "$log"
    result=""
    failed=0
    case $tool in
        inotifyd)
            command -v inotifyd >/dev/null 2>&1 || { echo "tool $tool: not available"; return 0; }
            inotifyd - "$dir:ncmydD" > "$log" 2>&1 &
            pid=$!
            sleep 3
            ready=0 ;;
        inotifywait)
            command -v inotifywait >/dev/null 2>&1 || { echo "tool $tool: not available"; return 0; }
            inotifywait -m -e create,modify,moved_from,moved_to,delete --format '%e %f' "$dir" > "$log" 2>&1 &
            pid=$!
            ready="Watches established" ;;
        node)
            command -v node >/dev/null 2>&1 || { echo "tool $tool: not available"; return 0; }
            node_watcher > "$W/watch.js"
            node "$W/watch.js" "$dir" > "$log" 2>&1 &
            pid=$!
            ready="^ready" ;;
        python)
            command -v python3 >/dev/null 2>&1 || { echo "tool $tool: not available"; return 0; }
            python_watcher > "$W/watch.py"
            python3 -u "$W/watch.py" "$dir" > "$log" 2>&1 &
            pid=$!
            ready="^ready" ;;
        entr)
            command -v entr >/dev/null 2>&1 || { echo "tool $tool: not available"; return 0; }
            : > "$dir/f"
            echo "$dir/f" | entr -n -p sh -c "echo changed" > "$log" 2>&1 &
            pid=$!
            sleep 3
            ready=0 ;;
        *) echo "unknown tool $tool"; return 1 ;;
    esac
    if [ "$ready" != 0 ] && ! wait_for "$log" "$ready" "$READY_TIMEOUT"; then
        echo "tool $tool: watcher not ready after ${READY_TIMEOUT}s"
        cat "$log"
        kill "$pid" 2>/dev/null
        status=1
        return 0
    fi
    case $tool in
        inotifyd)
            expect create '^n.*f$' write "$dir/f" one
            expect modify '^c.*f$' append "$dir/f" two
            expect rename '^y.*g$' mv "$dir/f" "$dir/g"
            expect delete '^d.*g$' rm "$dir/g" ;;
        inotifywait|python)
            expect create '^CREATE f$' write "$dir/f" one
            expect modify '^MODIFY f$' append "$dir/f" two
            expect rename '^MOVED_TO g$' mv "$dir/f" "$dir/g"
            expect delete '^DELETE g$' rm "$dir/g" ;;
        node)
            # fs.watch reports creation, renaming and deletion as "rename".
            expect create '^rename f$' write "$dir/f" one
            expect modify '^change f$' append "$dir/f" two
            expect rename '^rename g$' mv "$dir/f" "$dir/g"
            expect delete '^rename g$' rm "$dir/g" ;;
        entr)
            expect modify '^changed$' append "$dir/f" two ;;
    esac
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    echo "tool $tool:$result"
    if [ "$failed" = 1 ]; then
        status=1
        sed 's/^/    /' "$log"
    fi
}

for tool in "$@"; do
    run_tool "$tool"
done
[ "$status" = 0 ] && echo fsnotify-tools-ok
exit "$status"
