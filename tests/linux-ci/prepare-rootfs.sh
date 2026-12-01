#!/usr/bin/env bash
# Build the Alpine + Bun guest archive the same way the app bundle does:
# the minirootfs pinned in app/GuestARM64.xcconfig plus the musl Bun build and
# runtime libraries pinned in scripts/package-bun-rootfs.py. Every download is
# checked against its pinned SHA-256 before use.
#
# Usage: prepare-rootfs.sh OUT_DIR
# Output: OUT_DIR/alpine-bun-root.tar.gz
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project="$(cd "$here/../.." && pwd)"
out="${1:?usage: prepare-rootfs.sh OUT_DIR}"
mkdir -p "$out"

conf="$project/app/GuestARM64.xcconfig"
rootfs_url="$(sed -n 's/^ROOTFS_URL = //p' "$conf")"
rootfs_sha="$(sed -n 's/^ROOTFS_SHA256 = //p' "$conf")"
[ -n "$rootfs_url" ] && [ "${#rootfs_sha}" -eq 64 ] || { echo "cannot read rootfs pin from $conf" >&2; exit 1; }
alpine_branch="$(printf '%s\n' "$rootfs_url" | sed -n 's|.*/alpine/\(v[0-9.]*\)/.*|\1|p')"

# Read the Bun and runtime-library pins from the packaging script itself.
pins="$(python3 -I - "$project/scripts/package-bun-rootfs.py" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("package_bun", sys.argv[1])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
print("bun", mod.BUN_VERSION, mod.BUN_ARCHIVE_SHA256, mod.BUN_MEMBER.split("/")[0])
for pkg in mod.RUNTIME_PACKAGES:
    print("apk", pkg["name"], pkg["version"], pkg["sha256"])
PY
)"

fetch() {
    local url="$1" dest="$2" sha="$3"
    curl --fail --location --retry 3 --silent --show-error --output "$dest" "$url"
    echo "$sha  $dest" | sha256sum -c -
}

fetch "https://$rootfs_url" "$out/alpine-minirootfs.tar.gz" "$rootfs_sha"

apks=()
while read -r kind a b c d; do
    case "$kind" in
        bun)
            fetch "https://github.com/oven-sh/bun/releases/download/bun-v$a/$c.zip" "$out/bun.zip" "$b"
            ;;
        apk)
            fetch "https://dl-cdn.alpinelinux.org/alpine/$alpine_branch/main/aarch64/$a-$b.apk" "$out/$a.apk" "$c"
            apks+=("$out/$a.apk")
            ;;
    esac
done <<<"$pins"

python3 -I "$project/scripts/package-bun-rootfs.py" \
    "$out/alpine-minirootfs.tar.gz" "$out/bun.zip" "$out/alpine-bun-root.tar.gz" "$rootfs_sha" "${apks[@]}"
