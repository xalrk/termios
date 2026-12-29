#!/bin/sh
# Builds and runs tests/guest-commands/app-extras.m on a Mac: the Inbox
# hook's pure parts and imported fonts against the real Core Text.
#
#   sh tests/guest-commands/app-extras.sh [BUILD-DIRECTORY]
set -eu
cd "$(dirname "$0")/../.."
BUILD=${1:-build}
mkdir -p "$BUILD"
clang -fobjc-arc -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -DGUEST_ARM64=1 -Iapp \
    app/InboxHookPure.m app/ImportedFonts.m tests/guest-commands/app-extras.m \
    -framework Foundation -framework CoreText -framework CoreGraphics -o "$BUILD/app-extras"
"$BUILD/app-extras"
