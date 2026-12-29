#!/bin/bash
# Usage: run_full_disk.sh ISH FAKEFSIFY FOLDER
# Runs full_disk in the emulator with its files on a small file system of their
# own at FOLDER, which it fills, and starts the emulator again on the full
# disk. Linux, with sudo for the mount. The test program and what it printed
# stay in a temporary folder.
set -eu
ish=$(realpath "$1") fakefsify=$(realpath "$2")
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$3"
folder=$(realpath "$3")
work=$(mktemp -d)
sudo mount -t tmpfs -o "size=48m,mode=755,uid=$(id -u)" tmpfs "$folder"
trap 'sudo umount "$folder"' EXIT
mkdir "$work/root"
"${GUEST_CC:-musl-gcc}" -O1 -static -Wall "$here/full_disk.c" -o "$work/root/full_disk"
tar --owner=0 --group=0 --numeric-owner -C "$work/root" -cf "$work/root.tar" .
"$fakefsify" "$work/root.tar" "$folder/fake"
timeout 600 "$ish" -f "$folder/fake" /full_disk
df -k "$folder" | tail -1
timeout 60 "$ish" -f "$folder/fake" /full_disk list > "$work/first"
timeout 60 "$ish" -f "$folder/fake" /full_disk list > "$work/second"
diff "$work/first" "$work/second"
[ -s "$work/first" ]
echo "full disk, started again: ok ($(wc -l < "$work/first") names)"
