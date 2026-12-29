#!/usr/bin/env bash
# Run Makefile targets one after another, each under its own time limit, and
# record result and duration. A failing target never stops the ones after it.
#
# Usage: run-targets.sh SPEC_FILE REPORT_DIR [MAKE_ARG ...]
#
# MAKE_ARGs given on the command line apply to every target; a row's own
# MAKE_ARGs come later and win.
#
# SPEC_FILE has one target per line:  TARGET[~LABEL] TIMEOUT_SECONDS [MAKE_ARG ...]
# A ~LABEL suffix runs the same make target again under a different row name.
# Blank lines and lines starting with '#' are ignored. In MAKE_ARGs, @WS@ is
# replaced by the working directory and @TMP@ by $RUNNER_TEMP (or /tmp).
#
# Environment:
#   ASSUME_OLD      space-separated files passed to make as --assume-old, so a
#                   prerequisite that failed earlier is not rebuilt for every
#                   later target (a row never assumes its own target old)
#   KNOWN_FAILURES  space-separated targets that fail on the base branch; they
#                   are reported as baseline failures and do not fail the run
#
# Output: REPORT_DIR/targets.tsv, REPORT_DIR/summary.md, REPORT_DIR/logs/*.log
# An unexpected FAIL is rerun once; a pass then is reported as FLAKY.
# Exit status: 1 if any target outside KNOWN_FAILURES failed or timed out.
set -uo pipefail

spec="${1:?usage: run-targets.sh SPEC_FILE REPORT_DIR}"
reports="${2:?usage: run-targets.sh SPEC_FILE REPORT_DIR}"
shift 2
common=("$@")
ws="$PWD"
tmp="${RUNNER_TEMP:-/tmp}"
mkdir -p "$reports/logs"
tsv="$reports/targets.tsv"
printf 'target\tresult\tseconds\texit\n' >"$tsv"

is_known() {
    local t
    for t in ${KNOWN_FAILURES:-}; do [ "$t" = "$1" ] && return 0; done
    return 1
}

run_once() {
    local out="$1"
    # shellcheck disable=SC2086 # MAKE_ARGs are whitespace separated by design
    timeout -k 30 "$limit" make --no-print-directory "${extra[@]}" "$make_target" "${common[@]}" $args </dev/null 2>&1 | tee "$out"
    rc=${PIPESTATUS[0]}
    # Nested timeouts run in their own process groups; do not let a stray
    # emulator from a killed target disturb the next one.
    pkill -KILL -x ish 2>/dev/null || true
    if [ "$rc" -eq 0 ]; then
        result=PASS
    elif [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        result=TIMEOUT
    elif grep -q '^BLOCKER:' "$out"; then
        result=SKIP
    else
        result=FAIL
    fi
}

while read -r target limit args; do
    case "$target" in '' | '#'*) continue ;; esac
    args="${args//@WS@/$ws}"
    args="${args//@TMP@/$tmp}"
    make_target="${target%%~*}"
    extra=()
    for f in ${ASSUME_OLD:-}; do
        [ "$(basename "$f")" = "$make_target" ] || extra+=("--assume-old=$f")
    done
    log="$reports/logs/$target.log"
    echo "::group::$target (limit ${limit}s)"
    start=$(date +%s)
    run_once "$log"
    if [ "$result" = FAIL ] && ! is_known "$target"; then
        # Several targets are concurrency stress tests. Rerun an unexpected
        # failure once; a pass on retry is reported as FLAKY, with both logs kept.
        echo "$target failed; running it once more"
        mv "$log" "${log%.log}.first.log"
        run_once "$log"
        [ "$result" = PASS ] && result=FLAKY
    fi
    seconds=$(($(date +%s) - start))
    echo "::endgroup::"
    echo "$target: $result in ${seconds}s (exit $rc)"
    printf '%s\t%s\t%s\t%s\n' "$target" "$result" "$seconds" "$rc" >>"$tsv"
done <"$spec"

status=0
{
    echo "| Target | Result | Duration |"
    echo "|---|---|---:|"
    tail -n +2 "$tsv" | while IFS=$'\t' read -r target result seconds rc; do
        shown="$result"
        if [ "$result" = FAIL ] || [ "$result" = TIMEOUT ]; then
            if is_known "$target"; then shown="$result (baseline)"; else shown="**$result**"; fi
        fi
        printf '| `%s` | %s | %dm%02ds |\n' "$target" "$shown" $((seconds / 60)) $((seconds % 60))
    done
    echo
    if grep -q '^[^[:space:]]*~filtered' "$tsv"; then
        echo '`~filtered`: the same target run again with `GUEST_SHUTDOWN:` lines removed from the emulator stderr (tests/linux-ci/filtered-build.sh).'
        echo
    fi
    tail -n +2 "$tsv" | while IFS=$'\t' read -r target result seconds rc; do
        case "$result" in PASS) continue ;; esac
        log="$reports/logs/$target.log"
        [ "$result" = FLAKY ] && log="$reports/logs/$target.first.log"
        echo "<details><summary><code>$target</code>: $result (exit $rc), last lines</summary>"
        echo
        echo '```'
        grep -v '^::' "$log" | tail -n 25 | cut -c1-300
        echo '```'
        echo
        echo "</details>"
    done
} >"$reports/summary.md"

while IFS=$'\t' read -r target result seconds rc; do
    case "$result" in
        FAIL | TIMEOUT) is_known "$target" || status=1 ;;
    esac
done < <(tail -n +2 "$tsv")
exit "$status"
