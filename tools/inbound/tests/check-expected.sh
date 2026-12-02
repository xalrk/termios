#!/bin/sh
# check-expected.sh EXPECTED RESULTS.tsv...: fail when a check named in
# EXPECTED (one name per line, # comments) is not recorded as "works" in any
# of the results files. Prints a Markdown table of every result.
set -u
expected=$1
shift
cat "$@" > "${TMPDIR:-/tmp}/inbound-results.$$" || exit 2
all=${TMPDIR:-/tmp}/inbound-results.$$
echo '| Check | Result | Detail |'
echo '|---|---|---|'
awk -F'\t' '{r = $2; if (r == "fails") r = "**fails**"; printf "| `%s` | %s | %s |\n", $1, r, $3}' "$all"
status=0
while read -r name _; do
    case $name in ''|'#'*) continue ;; esac
    result=$(awk -F'\t' -v n="$name" '$1 == n {r = $2} END {print r}' "$all")
    if [ "$result" != works ]; then
        echo "regression: $name expected to work, got ${result:-not run}" >&2
        status=1
    fi
done < "$expected"
rm -f "$all"
exit $status
