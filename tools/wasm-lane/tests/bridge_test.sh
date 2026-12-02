#!/usr/bin/env bash
# End-to-end check of the front end's command transport, the interface the
# app's `termios jit-exec REQUEST RESPONSE` provides: termios jit runs
# `lane_host.py client URL REQUEST RESPONSE` against a running test bridge.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
LANE=$(dirname "$HERE")
REPO=$(cd "$LANE/../.." && pwd)
FRONT_END=$REPO/app/RootfsPatch.bundle/files/usr/local/bin/termios-jit
export TERMIOS_JIT_HOME=$LANE
WORK=$(mktemp -d)
LOG=$WORK/serve.log
python3 "$LANE/host/lane_host.py" serve --browser "${LANE_BROWSER:-chromium}" >"$LOG" 2>&1 &
SERVE=$!
trap 'kill $SERVE 2>/dev/null || true; rm -rf "$WORK"' EXIT
for _ in $(seq 120); do
    [ -s "$LOG" ] && break
    sleep 0.5
done
URL=$(head -1 "$LOG")
case $URL in http://*) ;; *) cat "$LOG"; exit 1 ;; esac

cp -r "$HERE/fixtures/errors" "$WORK/errors"
cd "$WORK/errors"
status=0
node "$LANE/vendor/typescript/lib/tsc.js" --noEmit -p . >"$WORK/expected" || status=$?
lane_status=0
TERMIOS_JIT_TRANSPORT="cmd:python3 $LANE/host/lane_host.py client $URL" TERMIOS_JIT_FALLBACK=0 \
    "$FRONT_END" tsc --noEmit -p . >"$WORK/actual" || lane_status=$?
diff "$WORK/expected" "$WORK/actual"
[ "$status" = "$lane_status" ] || { echo "exit $lane_status, expected $status"; exit 1; }

# A tool that writes files: outputs land in the project.
cp -r "$HERE/fixtures/esbuild-app" "$WORK/app"
cd "$WORK/app"
TERMIOS_JIT_TRANSPORT="cmd:python3 $LANE/host/lane_host.py client $URL" TERMIOS_JIT_FALLBACK=0 \
    "$FRONT_END" esbuild src/index.ts --bundle --outfile=dist/out.js --log-level=warning
node "$LANE/vendor/esbuild-wasm/bin/esbuild" src/index.ts --bundle --outfile="$WORK/ref.js" --log-level=warning
cmp dist/out.js "$WORK/ref.js"

# With the bridge gone the front end reports the lane as unavailable.
kill $SERVE
wait $SERVE 2>/dev/null || true
gone=0
TERMIOS_JIT_TRANSPORT="cmd:python3 $LANE/host/lane_host.py client $URL" TERMIOS_JIT_FALLBACK=0 \
    "$FRONT_END" tsc --noEmit -p . >/dev/null 2>&1 || gone=$?
[ "$gone" = 69 ] || { echo "expected 69 without a lane, got $gone"; exit 1; }
echo "bridge transport: tsc and esbuild outputs equal the reference; fallback status 69 without a lane"
