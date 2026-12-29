#!/usr/bin/env bash
# Prepare the benchmark guest and an identical native copy of it.
#
#  1. install the benchmark packages into the fakefs with apk, running under
#     the interpreter (timed; reported as a guest-only row)
#  2. copy the workloads, a generated JavaScript bundle and a snapshot of
#     SOURCE_TREE (as a fresh one-commit git repository) to /bench in the guest
#  3. export the fakefs with unfakefsify and unpack it as a native chroot, so
#     both sides run byte-identical binaries; /proc and /dev are mounted in it
#
# Usage: bench-prepare.sh ISH FAKEFS NATIVE_ROOT WORK_DIR SOURCE_TREE
# Needs passwordless sudo for step 3. Writes WORK_DIR/prepare.json.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ish="$(realpath "$1")"
fakefs="$(realpath "$2")"
native="$3"
work="$(mkdir -p "$4" && realpath "$4")"
src="$(realpath "$5")"
packages="${BENCH_PACKAGES:-nodejs git ripgrep}"
bundle_mib="${BENCH_BUNDLE_MIB:-24}"
unfakefsify="$(dirname "$ish")/tools/unfakefsify"

guest() {
    local limit="$1"
    shift
    timeout -k 10 "$limit" "$ish" -f "$fakefs" /bin/sh -c \
        "export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/root; $*"
}

echo ">>> guest: apk add $packages"
guest 60 'test -s /etc/resolv.conf || echo "nameserver 1.1.1.1" > /etc/resolv.conf'
apk_transport=https
start=$(date +%s.%N)
if ! guest 1200 "apk update && apk add --no-cache $packages"; then
    # The runtime test scripts use plain HTTP for the guest; packages are
    # still verified against the signed index.
    echo ">>> apk over HTTPS failed under the interpreter; retrying over HTTP" >&2
    apk_transport=http
    start=$(date +%s.%N)
    guest 60 "sed -i 's|https://|http://|g' /etc/apk/repositories"
    guest 1200 "apk update && apk add --no-cache $packages"
fi
apk_seconds=$(awk -v a="$start" -v b="$(date +%s.%N)" 'BEGIN { printf "%.2f", b - a }')

echo ">>> staging /bench"
stage="$work/stage"
rm -rf "$stage"
mkdir -p "$stage/bench/repo"
cp "$here"/workloads/*.js "$here"/workloads/*.mjs "$stage/bench/"
python3 -I "$here/bench.py" bundle "$stage/bench/bundle.mjs" "$bundle_mib"
# A smaller bundle for the repeated environment-setting runs (bench.py env).
python3 -I "$here/bench.py" bundle "$stage/bench/bundle-small.mjs" 6
tar -C "$src" --exclude=.git --exclude='./build-*' --exclude='./*-fakefs' --exclude=./ci-reports -cf - . |
    tar -C "$stage/bench/repo" -xf -
(
    cd "$stage/bench/repo"
    export GIT_AUTHOR_DATE=2000-01-01T00:00:00Z GIT_COMMITTER_DATE=2000-01-01T00:00:00Z
    git init -q -b main
    git add -A
    git -c user.name=bench -c user.email=bench@example.invalid commit -q -m snapshot
    # Leave one modified and one untracked file so status has output.
    echo '// modified' >>README.md
    echo untracked >untracked.txt
    echo "repo snapshot: $(git ls-files | wc -l) tracked files, $(du -sh --exclude=.git . | cut -f1)"
)
tar -C "$stage" --owner=0 --group=0 --numeric-owner -cf - bench |
    timeout -k 10 600 "$ish" -f "$fakefs" /bin/sh -c 'rm -rf /bench && tar -xf - -C /'

echo ">>> guest diagnostics (informational)"
# Rust programs (rg, rustc) have aborted at startup under the interpreter;
# record what the standard-descriptor check they perform sees.
if clang -O2 -static "$here/probes/std-fds.c" -o "$work/std-fds"; then
    tar -C "$work" -cf - std-fds | guest 60 'tar -xf - -C /tmp' || true
    echo "native, stdin /dev/null:"; "$work/std-fds" </dev/null || true
    echo "guest, stdin /dev/null:"; guest 60 /tmp/std-fds </dev/null || true
    echo "guest, stdin pipe:"; echo x | guest 60 /tmp/std-fds || true
    echo "guest, stdin pipe, stdout and stderr to a host file:"
    echo x | guest 60 /tmp/std-fds >"$work/std-fds.out" 2>&1 || true
    cat "$work/std-fds.out"
fi
echo "guest rg, stdin /dev/null:"; guest 60 'rg --version; echo "rg exit $?"' </dev/null || true
echo "guest rg, stdin pipe:"; echo x | guest 60 'rg --version; echo "rg exit $?"' || true
echo "guest rg, stdin from file:"; guest 60 'rg --version </etc/hostname; echo "rg exit $?"' </dev/null || true

echo ">>> exporting the guest to a native chroot"
native_source=unfakefsify
sudo rm -rf "$native"
sudo mkdir -p "$native"
if "$unfakefsify" "$fakefs" "$work/guest-export.tar.gz" && sudo tar --numeric-owner -xpf "$work/guest-export.tar.gz" -C "$native"; then
    :
else
    # Fall back to the same base archive plus the same packages installed by
    # apk natively; versions can then differ if the mirror changed meanwhile.
    echo ">>> unfakefsify export failed; building the native root from the base archive" >&2
    native_source=base-archive+apk
    sudo rm -rf "$native"
    sudo mkdir -p "$native"
    sudo tar --numeric-owner -xpf "${BASE_ARCHIVE:?BASE_ARCHIVE is needed for the fallback}" -C "$native"
    sudo cp /etc/resolv.conf "$native/etc/resolv.conf"
    sudo chroot "$native" /sbin/apk add --no-cache $packages
    tar -C "$stage" --owner=0 --group=0 --numeric-owner -cf - bench | sudo tar --numeric-owner -xpf - -C "$native"
fi
sudo mkdir -p "$native/proc" "$native/dev" "$native/tmp"
sudo mount -t proc proc "$native/proc"
sudo mount --bind /dev "$native/dev"

echo ">>> checking that guest and native binaries are identical"
same=true
for f in /usr/local/bin/bun /usr/bin/node /usr/bin/git /usr/bin/rg /bin/busybox /bench/bundle.mjs; do
    g="$(guest 300 "sha256sum $f" | cut -d' ' -f1)"
    n="$(sudo sha256sum "$native$f" | cut -d' ' -f1)"
    printf '%s guest=%s native=%s\n' "$f" "$g" "$n"
    [ -n "$g" ] && [ "$g" = "$n" ] || same=false
done

cat >"$work/prepare.json" <<EOF
{
  "packages": "$packages",
  "apk_transport": "$apk_transport",
  "apk_add_seconds": $apk_seconds,
  "native_root_source": "$native_source",
  "binaries_identical": $same,
  "bundle_mib": $bundle_mib
}
EOF
cat "$work/prepare.json"
