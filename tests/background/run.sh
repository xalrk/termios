#!/bin/sh
# Builds and runs the background unit tests. The C tests run anywhere with a C
# compiler; the notification store test needs macOS (Foundation).
set -eu
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/termios-background-tests"
mkdir -p "$out"
cc="${CC:-cc}"
flags="-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I app"

$cc $flags tests/background/safe_file_test.c app/SafeFile.c -o "$out/safe-file"
"$out/safe-file"
$cc $flags tests/background/gap_detector_test.c app/GapDetector.c app/SafeFile.c -lm -lpthread -o "$out/gap-detector"
"$out/gap-detector"
$cc $flags tests/background/location_access_test.c -o "$out/location-access"
"$out/location-access"
$cc $flags tests/background/keepalive_policy_test.c app/KeepAlivePolicy.c -lm -o "$out/keepalive-policy"
$cc $flags tests/background/signing_expiry_test.c -o "$out/signing-expiry"
"$out/signing-expiry"
"$out/keepalive-policy"
$cc $flags tests/background/signing_expiry_test.c -o "$out/signing-expiry"
"$out/signing-expiry"

if [ "$(uname -s)" = Darwin ]; then
    clang -fobjc-arc -Wall -Wextra -Werror -I app -framework Foundation \
        tests/background/notify_store_test.m app/NotifyStore.m app/SafeFile.c -o "$out/notify-store"
    "$out/notify-store"
    clang -fobjc-arc -Wall -Wextra -Werror -I app -framework Foundation \
        tests/background/journal_record_test.m app/JournalRecord.m app/SafeFile.c -o "$out/journal-record"
    "$out/journal-record"
    clang -fobjc-arc -Wall -Wextra -Werror -I app -framework Foundation \
        tests/background/roots_backup_test.m -o "$out/roots-backup"
    "$out/roots-backup"
else
    echo "notify store, journal record and roots backup: skipped (needs macOS)"
fi
CC="$cc" sh tests/imports/run.sh
