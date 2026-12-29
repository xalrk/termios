#!/bin/sh
# Tests of what the app decides about imported files, notices, questions and
# web page messages, and of the way it replaces files in the guest. They need
# a C compiler and no device.
set -eu
cd "$(dirname "$0")/../.."
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
cc="${CC:-cc}"

# The guest's file headers name sqlite's types and use none of them here.
printf 'typedef struct sqlite3 sqlite3;\ntypedef struct sqlite3_stmt sqlite3_stmt;\ntypedef struct sqlite3_mutex sqlite3_mutex;\n' \
    > "$out/sqlite3.h"
$cc -std=gnu11 -O1 -Wall -Wno-unused-function -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -I. -I"$out" \
    tests/imports/file_replace_test.c -o "$out/file-replace"
"$out/file-replace"

for name in background_hold notice_hold ble_question page_limits; do
    $cc -std=c11 -Wall -Wextra -Werror -Iapp "tests/imports/${name}_test.c" -o "$out/$name"
    "$out/$name"
done
