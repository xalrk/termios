#!/bin/sh
# Install termios-setup into the guest: PREFIX/lib/termios-setup holds the
# script and its profiles, PREFIX/bin/termios-setup links to it.
# Usage: sh install.sh [PREFIX]   (default /usr/local)
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
prefix=${1:-/usr/local}
lib=$prefix/lib/termios-setup

mkdir -p "$lib/profiles" "$prefix/bin"
# Replace the profile set as a whole so removed profiles disappear.
rm -f "$lib"/profiles/*.sh
cp "$here/termios-setup" "$here/doctor.sh" "$lib/"
cp "$here"/profiles/*.sh "$lib/profiles/"
chmod 0755 "$lib/termios-setup"
chmod 0644 "$lib/doctor.sh" "$lib"/profiles/*.sh
ln -sf "$lib/termios-setup" "$prefix/bin/termios-setup"
printf 'installed %s/bin/termios-setup (%s profiles)\n' "$prefix" "$(ls "$lib/profiles" | wc -l | tr -d ' ')"
