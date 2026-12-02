#!/usr/bin/env bash
# Build the profiling guest: the Alpine minirootfs pinned in
# app/GuestARM64.xcconfig, Node.js, Git and ripgrep from the Alpine
# repositories (pinned versions, signatures checked by apk), the musl Bun build
# pinned in scripts/package-bun-rootfs.py, the workload scripts, a generated
# JavaScript bundle and a source snapshot under /bench.
#
# apk runs natively in a chroot (the host is AArch64), so setup does not spend
# interpreter time. The same tree is kept as a native chroot for reference
# timings and converted to a fakefs for the interpreter.
#
# Usage: prepare-guest.sh FAKEFSIFY OUT_DIR SOURCE_TREE
# Output: OUT_DIR/native (chroot, needs root), OUT_DIR/fakefs, OUT_DIR/guest.json
# Environment: APK_PACKAGES (pinned "name=version" list), BUNDLE_MIB
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project="$(cd "$here/../.." && pwd)"
fakefsify="$(realpath "$1")"
out="$(mkdir -p "$2" && realpath "$2")"
src="$(realpath "$3")"
packages="${APK_PACKAGES:?set APK_PACKAGES to pinned name=version entries}"
bundle_mib="${BUNDLE_MIB:-20}"
dl="$out/downloads"
native="$out/native"
mkdir -p "$dl"

fetch() {
    local url="$1" dest="$2" sha="$3"
    curl --fail --location --retry 3 --silent --show-error --output "$dest" "$url"
    echo "$sha  $dest" | sha256sum -c -
}

conf="$project/app/GuestARM64.xcconfig"
rootfs_url="$(sed -n 's/^ROOTFS_URL = //p' "$conf")"
rootfs_sha="$(sed -n 's/^ROOTFS_SHA256 = //p' "$conf")"
[ -n "$rootfs_url" ] && [ "${#rootfs_sha}" -eq 64 ] || { echo "cannot read the rootfs pin" >&2; exit 1; }
fetch "https://$rootfs_url" "$dl/minirootfs.tar.gz" "$rootfs_sha"

read -r bun_version bun_sha bun_member < <(python3 -I - "$project/scripts/package-bun-rootfs.py" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("package_bun", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
print(mod.BUN_VERSION, mod.BUN_ARCHIVE_SHA256, mod.BUN_MEMBER)
PY
)
fetch "https://github.com/oven-sh/bun/releases/download/bun-v$bun_version/${bun_member%%/*}.zip" "$dl/bun.zip" "$bun_sha"
rm -rf "$dl/bun"
unzip -q "$dl/bun.zip" "$bun_member" -d "$dl/bun"

echo ">>> native root with: $packages"
sudo rm -rf "$native"
sudo mkdir -p "$native"
sudo tar --numeric-owner -xpzf "$dl/minirootfs.tar.gz" -C "$native"
sudo cp /etc/resolv.conf "$native/etc/resolv.conf"
# shellcheck disable=SC2086
sudo chroot "$native" /sbin/apk add --no-cache $packages
sudo install -D -m 0755 "$dl/bun/$bun_member" "$native/usr/local/bin/bun"
printf 'nameserver 1.1.1.1\n' | sudo tee "$native/etc/resolv.conf" >/dev/null

echo ">>> staging /bench"
stage="$out/stage"
rm -rf "$stage"
mkdir -p "$stage/bench/repo"
cp "$here"/workloads/* "$stage/bench/"
# Thread creation with each C library, static so they run on the Alpine guest.
"${CC:-clang}" -O2 -static -pthread "$here/thread-create.c" -o "$stage/bench/thread-create-glibc"
if command -v musl-gcc >/dev/null; then
    musl-gcc -O2 -static -pthread "$here/thread-create.c" -o "$stage/bench/thread-create-musl"
fi
python3 -I "$here/gen-bundle.py" "$stage/bench/bundle.mjs" "$bundle_mib"
head -c 8000000 "$stage/bench/bundle.mjs" >"$stage/bench/part8m.txt"
head -c 2000000 "$stage/bench/bundle.mjs" >"$stage/bench/part2m.txt"
tar -C "$src" --exclude=.git --exclude='./build*' --exclude='./*-fakefs' --exclude=./profile-out -cf - . |
    tar -C "$stage/bench/repo" -xf -
(
    cd "$stage/bench/repo"
    export GIT_AUTHOR_DATE=2000-01-01T00:00:00Z GIT_COMMITTER_DATE=2000-01-01T00:00:00Z
    git init -q -b main
    git add -A
    git -c user.name=profile -c user.email=profile@example.invalid commit -q -m snapshot
    echo '// modified' >>README.md
    echo untracked >untracked.txt
    echo "repo snapshot: $(git ls-files | wc -l) tracked files, $(du -sh --exclude=.git . | cut -f1)"
)
# A real repository with history for git log: a plain clone of this checkout.
git clone -q --no-hardlinks "$src" "$stage/bench/history"
echo "history clone: $(git -C "$stage/bench/history" rev-list --count HEAD) commits, $(du -sh "$stage/bench/history/.git" | cut -f1)"
sudo tar -C "$stage" --owner=0 --group=0 --numeric-owner -cf - bench | sudo tar --numeric-owner -xpf - -C "$native"

echo ">>> fakefs"
sudo tar --numeric-owner -C "$native" -czf "$out/guest.tar.gz" .
sudo chown "$(id -u):$(id -g)" "$out/guest.tar.gz"
rm -rf "$out/fakefs"
"$fakefsify" "$out/guest.tar.gz" "$out/fakefs"

# Mount after packing so the archive does not contain host /proc or /dev.
sudo mkdir -p "$native/proc" "$native/dev"
sudo mount -t proc proc "$native/proc"
sudo mount --bind /dev "$native/dev"

versions="$(sudo chroot "$native" /bin/sh -c 'apk info -v 2>/dev/null | grep -E "^(nodejs|git|ripgrep|musl|busybox|libstdc\+\+)-[0-9]" | sort | tr "\n" " "')"
cat >"$out/guest.json" <<EOF
{
  "rootfs": "$rootfs_url",
  "rootfs_sha256": "$rootfs_sha",
  "bun": "$bun_version",
  "bun_zip_sha256": "$bun_sha",
  "apk_requested": "$packages",
  "apk_installed": "$versions",
  "bundle_mib": $bundle_mib,
  "bundle_bytes": $(stat -c %s "$stage/bench/bundle.mjs")
}
EOF
cat "$out/guest.json"
