#!/usr/bin/env bash
# Build a minimal Debian arm64 root with Debian's debootstrap on an arm64
# Linux runner, verify the archive with the Debian archive keyring, and record
# what was used. Usage: make-debian-rootfs.sh DEST MANIFEST
#
# Needs: sudo, debootstrap, debian-archive-keyring (Ubuntu packages).
set -euo pipefail

DEST="$1"
MANIFEST="$2"
SUITE="${SUITE:-trixie}"
MIRROR="${MIRROR:-http://deb.debian.org/debian}"
KEYRING="${KEYRING:-/usr/share/keyrings/debian-archive-keyring.gpg}"
# Packages beyond minbase that the chroot tests exercise.
INCLUDE="${INCLUDE:-bash,ca-certificates,curl,git,python3,perl,gcc,libc6-dev,make,locales,procps,cron,bubblewrap,util-linux,strace,xz-utils,file,less}"

sudo rm -rf "$DEST"
start=$(date +%s)
# --force-check-gpg makes debootstrap fail instead of continuing unverified.
# debootstrap checks the Release signature with gpgv and every package
# against the SHA-256 listed in the signed Packages index.
sudo debootstrap --arch=arm64 --variant=minbase --force-check-gpg \
    --keyring="$KEYRING" --include="$INCLUDE" "$SUITE" "$DEST" "$MIRROR"
end=$(date +%s)

# apt sources for later use inside the chroot (signed-by the same archive keys
# that debootstrap installed into the root).
printf 'deb %s %s main\ndeb %s %s-updates main\ndeb http://security.debian.org/debian-security %s-security main\n' \
    "$MIRROR" "$SUITE" "$MIRROR" "$SUITE" "$SUITE" | sudo tee "$DEST/etc/apt/sources.list" >/dev/null
printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' | sudo tee "$DEST/etc/resolv.conf" >/dev/null
echo termios-debian | sudo tee "$DEST/etc/hostname" >/dev/null
sudo chroot "$DEST" apt-get clean

inrelease="$DEST/var/lib/apt/lists/$(echo "${MIRROR#*://}" | tr / _)_dists_${SUITE}_InRelease"
{
    echo "suite: $SUITE"
    echo "mirror: $MIRROR"
    echo "variant: minbase"
    echo "include: $INCLUDE"
    echo "debootstrap: $(dpkg-query -W -f '${Version}' debootstrap)"
    echo "keyring package: $(dpkg-query -W -f '${Package} ${Version}' debian-archive-keyring)"
    echo "keyring sha256: $(sha256sum "$KEYRING" | cut -d' ' -f1)"
    echo "debian_version: $(cat "$DEST/etc/debian_version")"
    echo "glibc: $(sudo chroot "$DEST" dpkg-query -W -f '${Version}' libc6)"
    echo "packages: $(sudo chroot "$DEST" dpkg-query -W | wc -l)"
    echo "size: $(sudo du -sh "$DEST" | cut -f1)"
    echo "debootstrap seconds: $((end - start))"
    if sudo test -f "$inrelease"; then
        echo "InRelease date: $(sudo sed -n 's/^Date: //p' "$inrelease")"
        echo "InRelease sha256: $(sudo sha256sum "$inrelease" | cut -d' ' -f1)"
    fi
} | tee "$MANIFEST"
