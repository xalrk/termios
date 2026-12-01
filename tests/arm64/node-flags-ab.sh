#!/usr/bin/env bash
# A/B of the JavaScript engines' code generation under the interpreter:
#   node: the flags kernel/exec.c injects (--jitless --no-lazy ...) versus
#         none (ISH_NODE_NO_ARG_INJECTION=1);
#   bun:  JavaScriptCore with its JIT (the default) versus BUN_JSC_useJIT=0.
# Each variant runs start-up, a CPU-bound script and npm installs of a small
# and a large pure-JavaScript package, REPEAT times, and records wall time,
# exit status and crash/hang markers. The variant's environment goes into
# /etc/profile.d of the fakefs, so login shells (and the repo's
# node-bun-perf-table.sh) pick it up.
#
#   ISH_BIN=... ROOTFS=<fakefs with node, npm and bun> tests/arm64/node-flags-ab.sh
set -uo pipefail
ISH_BIN="${ISH_BIN:?}"
ROOTFS="${ROOTFS:?}"
REPEAT="${REPEAT:-3}"
TIMEOUT_S="${TIMEOUT_S:-600}"
OUT="${OUT:-$PWD/node-ab}"
SMALL_PKG="${SMALL_PKG:-semver@7.6.3}"
LARGE_PKG="${LARGE_PKG:-typescript@5.6.3}"
LARGE_FILES="${LARGE_FILES:?number of files in the large package tarball}"
mkdir -p "$OUT"
RESULTS="$OUT/results.txt"
: > "$RESULTS"

guest() {
    timeout -k 10 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -lc \
        "export PATH=/usr/local/bin:/usr/bin:/bin HOME=/root NO_COLOR=1 CI=1 TERM=dumb; $1"
}

set_variant() {
    guest "mkdir -p /etc/profile.d && printf '%s\n' $1 > /etc/profile.d/zz-node-ab.sh" > /dev/null 2>&1
}

# case <variant> <name> <expect regex> <command>
run_case() {
    local variant=$1 name=$2 expect=$3 cmd=$4
    local i log start ms status verdict
    for i in $(seq 1 "$REPEAT"); do
        log="$OUT/$variant-$name-$i.log"
        start=$(date +%s%N)
        guest "$cmd" > "$log" 2>&1
        status=$?
        ms=$(( ($(date +%s%N) - start) / 1000000 ))
        verdict=ok
        if [ "$status" = 124 ] || [ "$status" = 137 ]; then
            verdict=hang
        elif grep -Eq 'Segmentation fault|GUEST_FATAL|SAFETY-VALVE|HOST CRASH|Bun has crashed|Illegal instruction|FATAL ERROR|Fatal error' "$log"; then
            verdict=crash
        elif [ "$status" != 0 ] || ! grep -Eq "$expect" "$log"; then
            verdict="fail($status)"
        fi
        local epoll=0
        epoll=$(grep -c 'epoll_wait: converting error' "$log" || true)
        echo "$variant|$name|$i|$verdict|$ms|$epoll" | tee -a "$RESULTS"
    done
}

run_variant() {
    local variant=$1
    run_case "$variant" node-startup '^ok$' "node -e 'console.log(\"ok\")'"
    run_case "$variant" node-cpu '^832040 ' "node -e 'function f(n){return n<2?n:f(n-1)+f(n-2)} const t=Date.now(); const r=f(30); console.log(r, Date.now()-t)'"
    run_case "$variant" node-json '^1536000$' "node -e 'const o={a:Array.from({length:128},(_,i)=>i),s:\"x\".repeat(26)}; let s=\"\"; for (let i=0;i<12000;i++) s=JSON.stringify(o); let n=0; for (let i=0;i<12000;i++) n+=JSON.parse(s).a.length; console.log(n)'"
    run_case "$variant" npm-small '^installed [0-9]' "rm -rf /tmp/ab-small && mkdir -p /tmp/ab-small && cd /tmp/ab-small && npm install --ignore-scripts --no-audit --no-fund --loglevel=error $SMALL_PKG && node -e 'console.log(\"installed\", require(\"semver\").valid(\"1.2.3\"))'"
    run_case "$variant" npm-large "^files $LARGE_FILES\$" "rm -rf /tmp/ab-large && mkdir -p /tmp/ab-large && cd /tmp/ab-large && npm install --ignore-scripts --no-audit --no-fund --loglevel=error $LARGE_PKG; echo files \$(find node_modules/typescript -type f | wc -l)"
    run_case "$variant" bun-startup '^ok$' "bun -e 'console.log(\"ok\")'"
    run_case "$variant" bun-cpu '^832040 ' "bun -e 'function f(n){return n<2?n:f(n-1)+f(n-2)} const t=Date.now(); const r=f(30); console.log(r, Date.now()-t)'"
}

guest "test -f /etc/resolv.conf || echo nameserver 1.1.1.1 > /etc/resolv.conf; node --version; bun --version" || true

# default: node gets the injected flags (no V8 JIT), Bun's JSC JIT is on.
# alternate: node runs without injected flags (V8 JIT on), Bun's JIT is off.
set_variant "'# default'"
run_variant default
set_variant "'export ISH_NODE_NO_ARG_INJECTION=1' 'export BUN_JSC_useJIT=0'"
run_variant alternate
guest "rm -f /etc/profile.d/zz-node-ab.sh" > /dev/null 2>&1
echo "results in $RESULTS"
