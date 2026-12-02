#!/bin/bash
# Builds Rg.framework, ripgrep as an in-process native program (see
# docs/NATIVE_PROGRAMS.md), from the release pinned in pin.sh.
#
#   build.sh ios|ios-sim OUTDIR [BUNDLE_ID]
#
# Fetches the release archive into a work directory outside any Git
# checkout, checks its SHA-256 and the commit it was made from, installs the
# pinned toolchain with the runner's rustup, and builds ripgrep's own binary
# target with `cargo build --locked` from the release's Cargo.lock. The
# binary is linked as a dynamic library that exports `main`; ripgrep's source
# is not changed.
#
# Work in progress: not yet run in CI.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$HERE/pin.sh"
platform=${1:?ios or ios-sim}
out=${2:?output directory}
bundle_id=${3:-dev.termios.app}
case $platform in
    ios) target=aarch64-apple-ios; supported=iPhoneOS ;;
    ios-sim) target=aarch64-apple-ios-sim; supported=iPhoneSimulator ;;
    *) echo "unknown platform $platform" >&2; exit 2 ;;
esac

work=${RG_WORK:-${RUNNER_TEMP:-/tmp}/termios-rg-build}
rm -rf "$work"
mkdir -p "$work/download" "$work/src"
archive="$work/download/ripgrep-$RG_TAG.tar.gz"
curl -sSfL --proto '=https' -o "$archive" "$RG_URL"
echo "$RG_SHA256  $archive" | shasum -a 256 -c -
# git get-tar-commit-id reads only the header, so it reads a file, not a pipe.
gzip -dc "$archive" >"$work/download/ripgrep.tar"
commit=$(git get-tar-commit-id <"$work/download/ripgrep.tar")
[ "$commit" = "$RG_COMMIT" ] || { echo "archive commit $commit, expected $RG_COMMIT" >&2; exit 1; }
echo "archive made from commit $commit"
tar -xf "$work/download/ripgrep.tar" -C "$work/src"
src="$work/src/ripgrep-$RG_TAG"

command -v rustup >/dev/null || { echo "rustup is not installed on this runner" >&2; exit 1; }
rustup toolchain install "$RUST_TOOLCHAIN" --profile minimal --target "$target"
export RUSTUP_TOOLCHAIN=$RUST_TOOLCHAIN
rustc --version
cargo --version

# The binary target, linked as a dylib exporting only main.
flags="-C link-arg=-dynamiclib -C link-arg=-Wl,-install_name,@rpath/Rg.framework/Rg"
flags="$flags -C link-arg=-Wl,-exported_symbol,_main"
var=CARGO_TARGET_$(echo "$target" | tr 'a-z-' 'A-Z_')_RUSTFLAGS
export "$var=$flags"
export IPHONEOS_DEPLOYMENT_TARGET=15.0
export CARGO_PROFILE_RELEASE_DEBUG=0
# build.rs runs `git rev-parse`; outside a checkout it finds nothing.
export GIT_CEILING_DIRECTORIES=$work
(cd "$src" && cargo fetch --locked --target "$target" &&
    cargo build --locked --offline --release --target "$target" --bin rg)

fw="$out/Rg.framework"
rm -rf "$fw"
mkdir -p "$fw"
cp "$src/target/$target/release/rg" "$fw/Rg"
xcrun strip -x "$fw/Rg"
sed -e "s/@BUNDLE_ID@/$bundle_id/" -e "s/@PLATFORM@/$supported/" "$HERE/Info.plist" >"$fw/Info.plist"
plutil -lint "$fw/Info.plist"
file "$fw/Rg"
nm -gU "$fw/Rg" | grep ' _main$'
ls -l "$fw/Rg"
(cd "$src" && cargo metadata --locked --offline --format-version 1 --filter-platform "$target") >"$out/rg-metadata.json"
python3 -I "$HERE/crates.py" "$out/rg-metadata.json"
