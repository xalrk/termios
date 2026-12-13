#!/bin/sh
# Builds Termios.ipa and Termios-widgets.ipa without Xcode; see README.md.
# Usage: build-ipa.sh [BUILD_DIR] [--run ID] [--bundle-id ID]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
: "${TERMIOS_SWIFT_TOOLCHAIN:?set TERMIOS_SWIFT_TOOLCHAIN to the Swift toolchain root}"
: "${TERMIOS_DARWIN_SDK:?set TERMIOS_DARWIN_SDK to the Darwin Swift SDK bundle}"
cache=${TERMIOS_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/termios-local-build}
build=$cache/build
case "${1:-}" in
    ''|-*) ;;
    *) build=$1; shift ;;
esac
export TERMIOS_SWIFT_TOOLCHAIN TERMIOS_DARWIN_SDK
exec python3 -I "$here/build.py" "$build" "$@"
