#!/usr/bin/env bash
# Download glibc toolchains from their publishers, check the pinned
# checksums, and unpack them into a Debian root. Usage: fetch-toolchains.sh ROOT
# Each archive comes from the publisher's own HTTPS download site; the
# digests were taken from the publisher's checksum files and are pinned here.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
ROOT="$1"
C="$OUT/cache"
mkdir -p "$C"

NODE_VERSION=24.22.3
NODE_SHA256=6e51a2ada00f0011cc266f65d98922b403d7ad88f809ca2aa615a5fe1ce6e86c
GO_VERSION=1.27.4
GO_SHA256=3392582988a273a87ab5043ee1b2c9c17a2c3c00580bf9326c47a2e0aaaeac92
DOTNET_VERSION=10.0.15
DOTNET_SHA512=e2e8b907d9eb6c239cccf5c1fe67fd9a72c56fddccedca9ba41c8a53ff034293b335fdd9f7ab504f09bf7b3f165e0d14e34fc9ea1f06cc0e86d0dfb06d274b6a
RUSTUP_VERSION=1.29.3
RUSTUP_SHA256=9f608c142e0e38a78957d0661ba1dfaf0b6fb37184cfaa4b9a0aa57af6184282

fetch "https://nodejs.org/dist/v$NODE_VERSION/node-v$NODE_VERSION-linux-arm64.tar.xz" \
    "$NODE_SHA256" "$C/node.tar.xz"
fetch "https://go.dev/dl/go$GO_VERSION.linux-arm64.tar.gz" "$GO_SHA256" "$C/go.tar.gz"
fetch "https://builds.dotnet.microsoft.com/dotnet/Runtime/$DOTNET_VERSION/dotnet-runtime-$DOTNET_VERSION-linux-arm64.tar.gz" \
    "$DOTNET_SHA512" "$C/dotnet.tar.gz"
fetch "https://static.rust-lang.org/rustup/archive/$RUSTUP_VERSION/aarch64-unknown-linux-gnu/rustup-init" \
    "$RUSTUP_SHA256" "$C/rustup-init"

sudo mkdir -p "$ROOT/opt/node" "$ROOT/opt/dotnet" "$ROOT/usr/local"
sudo tar -xJf "$C/node.tar.xz" -C "$ROOT/opt/node" --strip-components=1 --no-same-owner
sudo tar -xzf "$C/go.tar.gz" -C "$ROOT/usr/local" --no-same-owner
sudo tar -xzf "$C/dotnet.tar.gz" -C "$ROOT/opt/dotnet" --no-same-owner
sudo install -m 0755 "$C/rustup-init" "$ROOT/root/rustup-init"

{
    echo "node: $NODE_VERSION ($(du -sh "$C/node.tar.xz" | cut -f1) download, $(sudo du -sh "$ROOT/opt/node" | cut -f1) unpacked)"
    echo "go: $GO_VERSION ($(du -sh "$C/go.tar.gz" | cut -f1) download, $(sudo du -sh "$ROOT/usr/local/go" | cut -f1) unpacked)"
    echo "dotnet runtime: $DOTNET_VERSION ($(du -sh "$C/dotnet.tar.gz" | cut -f1) download, $(sudo du -sh "$ROOT/opt/dotnet" | cut -f1) unpacked)"
    echo "rustup-init: $RUSTUP_VERSION ($(du -sh "$C/rustup-init" | cut -f1))"
} | tee "$OUT/toolchains-manifest.txt"
