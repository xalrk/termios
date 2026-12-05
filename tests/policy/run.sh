#!/usr/bin/env bash
# Builds and runs the guest policy tests: the C decision core, the command
# coverage check, the deterministic fuzz test and the file containment of
# native programs everywhere, and on macOS also
# the broker (Foundation and Security) in standalone mode.
# Sanitizers are used when the compiler provides them.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FLAGS=(-std=c11 -O1 -g -Wall -Wextra -Wno-missing-field-initializers -Werror -I"$PROJECT")
SANITIZE=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
if ! echo 'int main(void){return 0;}' | "$CC" "${SANITIZE[@]}" -x c - -o "$TMP/probe" 2>/dev/null; then
    SANITIZE=()
fi
if [[ $(uname) == Linux ]]; then FLAGS+=(-D_DEFAULT_SOURCE); fi
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/policy-core.c" "$PROJECT/app/GuestPolicyCore.c" -o "$TMP/policy-core"
"$TMP/policy-core"
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/command-coverage.c" "$PROJECT/app/GuestCommandPolicy.c" \
    "$PROJECT/app/GuestPolicyCore.c" -o "$TMP/command-coverage"
"$TMP/command-coverage" "$PROJECT"
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/fuzz.c" "$PROJECT/app/GuestPolicyCore.c" -o "$TMP/fuzz"
"$TMP/fuzz" "${POLICY_FUZZ_ITERATIONS:-200000}"
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/native-contain.c" -o "$TMP/native-contain"
"$TMP/native-contain"
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/native-turn.c" -o "$TMP/native-turn" -lpthread
"$TMP/native-turn"
if [[ $(uname) == Darwin ]]; then
    clang -fobjc-arc -O1 -g -Wall -Wextra -Wno-missing-field-initializers -Werror "${SANITIZE[@]}" \
        -DGUEST_POLICY_STANDALONE=1 -I"$PROJECT/app" -I"$PROJECT" \
        "$HERE/policy-broker.m" "$PROJECT/app/GuestPolicy.m" "$PROJECT/app/GuestActivity.m" \
        "$PROJECT/app/GuestPolicyCore.c" "$PROJECT/app/GuestCommandPolicy.c" \
        -framework Foundation -framework Security -o "$TMP/policy-broker"
    "$TMP/policy-broker"
fi
