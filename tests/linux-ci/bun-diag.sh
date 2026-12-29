#!/usr/bin/env bash
# Bun diagnostics under the emulator.
#
#  trace    Runs the runtime-coverage Bun fixture (`bun run index.ts` with
#           stdout to a pipe, a guest file and a host file) with the release
#           emulator, then again with an emulator built with -Dlog=strace,
#           and natively under strace in a chroot of the same guest archive.
#           Writes OUT/bun-trace.md: exit status of each variant and every
#           system call that failed, plus stubbed system calls that were hit.
#  profile  Runs Bun's profile build (same release, with symbols) under the
#           exact-dispatch profile emulator and attributes executed guest
#           instructions to functions: OUT/bun-profile.md.
#
# Usage:
#   bun-diag.sh trace ISH ISH_STRACE FAKEFS BASE_ARCHIVE WORK OUT
#   bun-diag.sh profile ISH_PROFILE FAKEFS BUN_PROFILE_ZIP WORK OUT
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project="$(cd "$here/../.." && pwd)"
guest_path=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin

guest() { # EMULATOR FAKEFS LIMIT SCRIPT
    timeout -k 10 "$3" "$1" -f "$2" /bin/sh -c "export PATH=$guest_path HOME=/root; $4"
}

write_fixture() { # DIR: the files tests/arm64/runtime-coverage.sh uses for its Bun rows
    mkdir -p "$1/localdep"
    cat >"$1/package.json" <<'EOF'
{
  "name": "bun-runtime-coverage",
  "private": true,
  "type": "module",
  "dependencies": {
    "localdep": "file:./localdep"
  }
}
EOF
    cat >"$1/localdep/package.json" <<'EOF'
{
  "name": "localdep",
  "version": "1.0.0",
  "type": "module",
  "exports": "./index.js"
}
EOF
    echo 'export const marker = "bun-localdep-ok";' >"$1/localdep/index.js"
    cat >"$1/index.ts" <<'EOF'
import { writeFileSync, readFileSync } from "node:fs";
import { marker } from "localdep";

writeFileSync("/tmp/runtime-coverage/bun/output.txt", marker + "\n");
process.stdout.write(readFileSync("/tmp/runtime-coverage/bun/output.txt", "utf8"));
EOF
}

# name|command, run from /tmp/runtime-coverage/bun
VARIANTS=(
    "pipe-to-grep|bun run index.ts | grep -qx bun-localdep-ok"
    "pipe-to-cat|bun run index.ts | cat"
    "guest-file|bun run index.ts > /tmp/bun-out.txt && cat /tmp/bun-out.txt"
    "host-stdout|bun run index.ts"
)

trace() {
    local ish="$1" ish_strace="$2" fakefs="$3" base="$4" work="$5" out="$6"
    local fixture="$work/fixture" native="$work/native-root"
    mkdir -p "$out" "$work"
    rm -rf "$fixture"
    write_fixture "$fixture/runtime-coverage/bun"
    tar -C "$fixture" -cf - runtime-coverage | guest "$ish" "$fakefs" 120 'mkdir -p /tmp && tar -xf - -C /tmp'
    guest "$ish" "$fakefs" 600 'cd /tmp/runtime-coverage/bun && bun install' >"$out/guest-install.log" 2>&1
    echo "guest bun install: exit $?"

    sudo rm -rf "$native"
    sudo mkdir -p "$native"
    sudo tar --numeric-owner -xpf "$base" -C "$native"
    sudo mkdir -p "$native/proc" "$native/dev" "$native/tmp"
    sudo mount -t proc proc "$native/proc"
    sudo mount --bind /dev "$native/dev"
    tar -C "$fixture" -cf - runtime-coverage | sudo tar -xf - -C "$native/tmp"
    sudo chroot "$native" /bin/sh -c "export PATH=$guest_path HOME=/root; cd /tmp/runtime-coverage/bun && bun install" \
        >"$out/native-install.log" 2>&1
    echo "native bun install: exit $?"

    {
        echo "### Bun fixture: \`bun run index.ts\` (as in the runtime-coverage row)"
        echo
        echo "| Variant | Guest exit | Guest output (stdout and stderr, last lines) | Native exit |"
        echo "|---|---:|---|---:|"
    } >"$out/bun-trace.md"
    local i=0 entry name cmd
    for entry in "${VARIANTS[@]}"; do
        i=$((i + 1))
        name="${entry%%|*}"
        cmd="cd /tmp/runtime-coverage/bun && ${entry#*|}"
        guest "$ish" "$fakefs" 300 "$cmd" </dev/null >"$out/guest-$name.log" 2>&1
        local grc=$?
        guest "$ish_strace" "$fakefs" 600 "$cmd" </dev/null >"$out/guest-$name.stdout" 2>"$out/ish-strace-$name.log"
        sudo strace -f -qq -o "$out/native-strace-$name.log" \
            chroot "$native" /bin/sh -c "export PATH=$guest_path HOME=/root; $cmd" </dev/null >"$out/native-$name.log" 2>&1
        local nrc=$?
        sudo chown "$(id -u):$(id -g)" "$out/native-strace-$name.log" 2>/dev/null
        local tail_text
        tail_text="$(grep -v '^GUEST_SHUTDOWN' "$out/guest-$name.log" | tail -n 6 | tr '\n' ' ' | sed 's/|/\\|/g' | cut -c1-300)"
        echo "| $name | $grc | $tail_text | $nrc |" >>"$out/bun-trace.md"
        echo "$name: guest exit $grc, native exit $nrc"
    done
    for entry in "${VARIANTS[@]}"; do
        name="${entry%%|*}"
        {
            echo
            echo "### Variant $name"
            echo
            python3 -I "$here/trace_summary.py" ish "$out/ish-strace-$name.log" "$project/kernel/arch/arm64/calls.c"
            python3 -I "$here/trace_summary.py" strace "$out/native-strace-$name.log"
        } >>"$out/bun-trace.md"
    done
    sudo umount "$native/proc" "$native/dev" 2>/dev/null
    gzip -f "$out"/ish-strace-*.log "$out"/native-strace-*.log
    cat "$out/bun-trace.md"
}

profile() {
    local ish_prof="$1" fakefs="$2" zip="$3" work="$4" out="$5"
    mkdir -p "$out" "$work/bun-profile" "$work/prof-stage/bench"
    unzip -q -o "$zip" -d "$work/bun-profile"
    local bin
    bin="$(find "$work/bun-profile" -type f -name 'bun-profile' | head -1)"
    [ -n "$bin" ] || { echo "no bun-profile in $zip" >&2; return 1; }
    mkdir -p "$work/prof-stage/usr/local/bin"
    cp "$bin" "$work/prof-stage/usr/local/bin/bun-profile"
    cp "$here"/workloads/*.js "$here"/workloads/*.mjs "$work/prof-stage/bench/"
    python3 -I "$here/bench.py" bundle "$work/prof-stage/bench/bundle-prof.mjs" 2
    tar -C "$work/prof-stage" --owner=0 --group=0 --numeric-owner -cf - usr bench |
        guest "$ish_prof" "$fakefs" 600 'tar -xf - -C /'

    : >"$out/bun-profile.md"
    local runs=(
        "import-jit|BUN_RUNTIME_TRANSPILER_CACHE_PATH=0 bun-profile load.mjs /bench/bundle-prof.mjs"
        "import-nojit|BUN_RUNTIME_TRANSPILER_CACHE_PATH=0 BUN_JSC_useJIT=0 bun-profile load.mjs /bench/bundle-prof.mjs"
        "cpu-nojit|BUN_JSC_useJIT=0 bun-profile cpu.js 60"
    )
    local entry name cmd start rc
    for entry in "${runs[@]}"; do
        name="${entry%%|*}"
        cmd="cd /bench && ${entry#*|}"
        start=$(date +%s)
        ISH_BLOCK_PROF_FILE="$out/profile-$name.txt" guest "$ish_prof" "$fakefs" 1500 "$cmd" </dev/null \
            >"$out/profile-$name.log" 2>&1
        rc=$?
        {
            echo
            echo "### Profile: $name (exit $rc, $(($(date +%s) - start)) s under the exact-dispatch build)"
            echo
            echo "\`${entry#*|}\`"
            echo
            if [ -s "$out/profile-$name.txt" ]; then
                python3 -I "$here/prof_symbolize.py" "$out/profile-$name.txt" \
                    --map "/usr/local/bin/bun-profile=$bin" --top 40
            else
                echo "No profile written."
                tail -n 5 "$out/profile-$name.log"
            fi
        } >>"$out/bun-profile.md"
        gzip -f "$out/profile-$name.txt" 2>/dev/null
    done
    cat "$out/bun-profile.md"
}

case "${1:-}" in
    trace) shift; trace "$@" ;;
    profile) shift; profile "$@" ;;
    *) sed -n '2,20p' "$0"; exit 2 ;;
esac
