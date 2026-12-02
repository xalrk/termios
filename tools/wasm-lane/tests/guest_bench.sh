#!/usr/bin/env bash
# Time the mid-sized type-check inside the Termios guest under the
# interpreter, on an AArch64 Linux host with the command-line runtime built
# (CC=clang make build-arm64-linux). Creates an Alpine fakefs from the
# minirootfs pinned in app/GuestARM64.xcconfig (SHA-256 checked), installs
# nodejs, npm, python3 and esbuild with apk, copies in the pinned TypeScript
# package, the TypeScript 7 native binary and the generated project, and
# times:
#   - tsc 6 (tsc.js) under guest Node, launched the way the runtime launches
#     Node (flags injected by kernel/exec.c);
#   - the TypeScript 7 native linux-arm64 binary in the guest;
#   - esbuild (Alpine's native package) bundling the project;
#   - the termios jit front end collecting and hashing the file set.
# Writes JSON to $1 (default guest-bench.json) and a Markdown table to $2.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
LANE=$(dirname "$HERE")
REPO=$(cd "$LANE/../.." && pwd)
OUT_JSON=${1:-guest-bench.json}
OUT_MD=${2:-/dev/stdout}
ISH=${ISH_BIN:-$REPO/build-arm64-linux/ish}
FAKEFSIFY=${FAKEFSIFY:-$REPO/build-arm64-linux/tools/fakefsify}
WORK=${GUEST_BENCH_WORK:-$(mktemp -d)}
ROOTFS=$WORK/alpine-fakefs
RUN_TIMEOUT=${RUN_TIMEOUT:-2400}

url=$(sed -n 's/^ROOTFS_URL = //p' "$REPO/app/GuestARM64.xcconfig")
sum=$(sed -n 's/^ROOTFS_SHA256 = //p' "$REPO/app/GuestARM64.xcconfig")
tarball=$WORK/$(basename "$url")
if [ ! -f "$tarball" ]; then
    curl -fsSL --proto '=https' -o "$tarball" "https://$url"
fi
echo "$sum  $tarball" | sha256sum -c -
rm -rf "$ROOTFS"
"$FAKEFSIFY" "$tarball" "$ROOTFS"

guest() {
    timeout "$RUN_TIMEOUT" "$ISH" -f "$ROOTFS" /bin/sh -c "export HOME=/root PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin NO_COLOR=1; $1"
}

push() { # host-dir guest-dir
    tar -C "$1" -cf - . | guest "rm -rf '$2' && mkdir -p '$2' && tar -xf - -C '$2'"
}

# apk verifies the signed package index with the keys in the minirootfs; the
# existing guest tests use plain HTTP mirrors for the same reason as here
# (TLS in the interpreted guest is slow).
guest "echo 'nameserver 1.1.1.1' > /etc/resolv.conf"

# The guest side of the lane as the overlay installs it, then termios jit
# setup under BusyBox alone (no Python yet): download over HTTPS with
# BusyBox wget, sha512 check, install.
push "$REPO/app/RootfsPatch.bundle/files/usr/local" /usr/local
setup_start=$(date +%s%N)
setup_status=0
guest "/usr/local/bin/termios-jit setup" >"$WORK/setup.out" 2>&1 || setup_status=$?
setup_ms=$(( ($(date +%s%N) - setup_start) / 1000000 ))
check_status=0
guest "/usr/local/bin/termios-jit setup --check && command -v python3 || true" >"$WORK/setup-check.out" 2>&1 || check_status=$?
cat "$WORK/setup.out" "$WORK/setup-check.out"
# A tampered lock entry must be refused.
tamper_status=0
guest "sed 's/\t[0-9a-f]\{128\}\t/\t$(printf '%0128d' 0)\t/' /usr/local/lib/termios-jit/vendor.lock.tsv >/tmp/bad.tsv && TERMIOS_JIT_HOME=/tmp/jh TERMIOS_JIT_LOCK=/tmp/bad.tsv /usr/local/bin/termios-jit setup" \
    >"$WORK/setup-tamper.out" 2>&1 || tamper_status=$?
cat "$WORK/setup-tamper.out"

guest "sed -i 's|https://|http://|g' /etc/apk/repositories"
guest "apk update >/dev/null && apk add --no-cache nodejs npm python3 esbuild >/dev/null"
versions=$(guest "node --version; python3 --version; esbuild --version; cat /etc/alpine-release")
echo "$versions"

stage=$WORK/stage
rm -rf "$stage"
mkdir -p "$stage/ts" "$stage/tsgo" "$stage/fe"
cp -r "$LANE/vendor/typescript/." "$stage/ts/"
cp "$LANE/vendor/tsgo-linux-arm64/lib/"* "$stage/tsgo/"
chmod 755 "$stage/tsgo/tsc"
cat >"$stage/fe/collect.py" <<'PY'
# The front end's collection (listing and hashing) in the guest: a first run,
# then a run that reuses the hash cache.
import sys, time
sys.path.insert(0, "/usr/local/lib/termios-jit")
import termios_jit as t
for name in ("cold", "warm"):
    cache = t.HashCache()
    start = time.time()
    files, root, options = t.build_job("tsc", ["--noEmit", "-p", "."], "/work/midsize", cache)
    cache.save()
    print("%s entries=%d bytes=%d ms=%d" % (name, len(files.entries), files.supplied, (time.time() - start) * 1000))
PY
python3 "$HERE/gen_midsize.py" "$stage/midsize" --domains 40
mkdir -p "$stage/midsize/node_modules/@types"
cp -r "$LANE/vendor/types-node" "$stage/midsize/node_modules/@types/node"
cp -r "$LANE/vendor/undici-types" "$stage/midsize/node_modules/undici-types"
push "$stage/ts" /opt/ts
push "$stage/tsgo" /opt/tsgo
push "$stage/fe" /opt/fe
push "$stage/midsize" /work/midsize

# What the guest's Node actually runs with.
node_flags=$(guest "node -p 'process.execArgv.join(\" \")'" | tail -1)
echo "guest node flags: $node_flags"

# Host-side wall time of one guest command, in milliseconds; output kept.
time_guest() { # name command
    local name=$1 cmd=$2 start end status=0
    start=$(date +%s%N)
    guest "cd /work/midsize && $cmd" >"$WORK/$name.out" 2>&1 || status=$?
    end=$(date +%s%N)
    echo "$name $(( (end - start) / 1000000 )) $status"
}

results=()
results+=("$(time_guest guest_startup 'node -e 0')")
results+=("$(time_guest guest_tsc6_node 'node /opt/ts/lib/tsc.js --noEmit -p .')")
results+=("$(time_guest guest_tsgo '/opt/tsgo/tsc --noEmit -p .')")
results+=("$(time_guest guest_tsgo_single '/opt/tsgo/tsc --noEmit -p . --singleThreaded')")
results+=("$(time_guest guest_esbuild 'esbuild src/main.ts --bundle --platform=node --outfile=/tmp/main.js --log-level=warning')")
results+=("$(time_guest guest_frontend_collect "python3 /opt/fe/collect.py")")

for r in "${results[@]}"; do echo "$r"; done

# Output must match the host's run of the same programs. The runtime adds a
# GUEST_SHUTDOWN line on stderr, which is dropped before comparing.
clean() { grep -v -e '^$' -e '^GUEST_SHUTDOWN:' "$1" || true; }
host_out=$WORK/host_tsc.out
(cd "$stage/midsize" && node "$LANE/vendor/typescript/lib/tsc.js" --noEmit -p . >"$host_out" || true)
if diff <(clean "$host_out") <(clean "$WORK/guest_tsc6_node.out") >"$WORK/tsc6.diff"; then same=true; else same=false; cat "$WORK/tsc6.diff" | head -20; fi
# The TypeScript 7 binary on the host, for its output and exit status.
cp -r "$stage/tsgo" "$WORK/tsgo-host"
tsgo_host_status=0
(cd "$stage/midsize" && "$WORK/tsgo-host/tsc" --noEmit -p . >"$WORK/host_tsgo.out") || tsgo_host_status=$?
if diff <(clean "$WORK/host_tsgo.out") <(clean "$WORK/guest_tsgo.out") >"$WORK/tsgo.diff"; then tsgo_same=true; else tsgo_same=false; head -20 "$WORK/tsgo.diff"; fi
echo "tsc 6 output equal: $same; tsgo output equal: $tsgo_same; tsgo exit on host: $tsgo_host_status"

python3 - "$OUT_JSON" "$OUT_MD" "$node_flags" "$versions" "$same" "$WORK" "$tsgo_same" "$tsgo_host_status" \
    "$setup_status $setup_ms $check_status $tamper_status" "${results[@]}" <<'EOF'
import json, sys
out_json, out_md, flags, versions, same, work, tsgo_same, tsgo_host_status, setup = sys.argv[1:10]
setup_status, setup_ms, check_status, tamper_status = (int(x) for x in setup.split())
rows = {}
for line in sys.argv[10:]:
    name, ms, status = line.split()
    with open("%s/%s.out" % (work, name), errors="replace") as f:
        tail = f.read()[-1500:]
    rows[name] = {"ms": int(ms), "status": int(status), "output_tail": tail}
data = {"guest_node_flags": flags, "versions": versions.split("\n"), "tsc6_diagnostics_match_host": same == "true",
        "tsgo_output_matches_host": tsgo_same == "true", "tsgo_host_exit": int(tsgo_host_status),
        "setup": {"status": setup_status, "ms": setup_ms, "check_status": check_status,
                  "tampered_lock_status": tamper_status,
                  "output": open("%s/setup.out" % work, errors="replace").read()[-1500:]},
        "runs": rows}
with open(out_json, "w") as f:
    json.dump(data, f, indent=1)
labels = {
    "guest_startup": "Guest `node -e 0` (start-up only)",
    "guest_tsc6_node": "Guest: tsc 6.0.3 under guest Node (jitless, interpreted)",
    "guest_tsgo": "Guest: TypeScript 7.0.2 native linux-arm64 binary (interpreted)",
    "guest_tsgo_single": "Guest: TypeScript 7.0.2, --singleThreaded",
    "guest_esbuild": "Guest: Alpine esbuild bundling the project",
    "guest_frontend_collect": "Guest: termios jit (Python) collecting and hashing the file set, twice (see output)",
}
lines = ["## Termios guest timing (interpreter, this runner)", "",
         "Guest Node runs with: `%s`. Guest versions: %s. tsc 6 diagnostics equal the host run: %s." % (
             flags, ", ".join(v for v in versions.split("\n") if v), same), "",
         "TypeScript 7 output equals the host run: %s; its exit status on the host: %s." % (tsgo_same, tsgo_host_status), "",
         "`termios jit setup` under BusyBox in the guest: exit %d in %d ms; `--check` exit %d; with a wrong sha512 in the lock: exit %d." % (
             setup_status, setup_ms, check_status, tamper_status), "",
         "| Run | Wall ms | Exit |", "|---|---:|---:|"]
for name, row in rows.items():
    lines.append("| %s | %d | %d |" % (labels.get(name, name), row["ms"], row["status"]))
with open(out_md, "a") as f:
    f.write("\n".join(lines) + "\n\n")
EOF
