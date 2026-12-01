#!/bin/sh
# Builds and runs the background unit tests. The C tests run anywhere with a C
# compiler; the notification store test needs macOS (Foundation).
set -eu
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/termios-background-tests"
mkdir -p "$out"
cc="${CC:-cc}"
flags="-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I app"

$cc $flags tests/background/gap_detector_test.c app/GapDetector.c -lm -lpthread -o "$out/gap-detector"
"$out/gap-detector"
$cc $flags tests/background/keepalive_policy_test.c app/KeepAlivePolicy.c -o "$out/keepalive-policy"
"$out/keepalive-policy"

if [ "$(uname -s)" = Darwin ]; then
    clang -fobjc-arc -Wall -Wextra -Werror -I app -framework Foundation \
        tests/background/notify_store_test.m app/NotifyStore.m -o "$out/notify-store"
    "$out/notify-store"
else
    echo "notify store: skipped (needs macOS)"
fi
