#!/bin/sh
# Install a copy of termios-setup from a source archive or checkout.
# PREFIX/bin/termios-setup is the script; PREFIX/share/termios/setup holds
# doctor.sh and the profiles. The default PREFIX, ~/.local, keeps this copy
# apart from the one the app installs under /usr/local and replaces on
# updates. termios setup base puts ~/.local/bin after the system's folders on
# PATH (a program of the user's cannot stand in for sudo), so this copy runs
# by its full path, ~/.local/bin/termios-setup, while the app's is installed.
# Usage: sh install.sh [PREFIX]
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
prefix=${1:-$HOME/.local}
share=$prefix/share/termios/setup

mkdir -p "$share/profiles" "$prefix/bin"
# Replace the profile set as a whole so removed profiles disappear.
rm -f "$share"/profiles/*.sh
cp "$here/doctor.sh" "$share/"
cp "$here"/profiles/*.sh "$share/profiles/"
cp "$here/termios-setup" "$prefix/bin/termios-setup.new"
chmod 0755 "$prefix/bin/termios-setup.new"
mv "$prefix/bin/termios-setup.new" "$prefix/bin/termios-setup"
chmod 0644 "$share/doctor.sh" "$share"/profiles/*.sh
printf 'installed %s/bin/termios-setup (%s profiles)\n' "$prefix" "$(ls "$share/profiles" | wc -l | tr -d ' ')"
