#!/usr/bin/env bash
# Build every sample natively in an Alpine container: a clean device and
# simulator build, an incremental device build after a one-file edit, and a
# one-job clean build of Controls; also the command-line tests and the header
# cost measurement.
# Usage: native-run.sh OUT
# Environment: ALPINE_IMAGE (pinned image reference), SAMPLES (default: all).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tool="$(dirname "$here")"
out="$(mkdir -p "$1" && cd "$1" && pwd)"
image="${ALPINE_IMAGE:?set ALPINE_IMAGE}"
samples="${SAMPLES:-Hello Lists Shapes Controls Game TodoWeb}"

docker run --rm -e SAMPLES="$samples" -e OWNER="$(id -u):$(id -g)" \
    -v "$tool:/mnt/src:ro" -v "$out:/mnt/out" "$image" sh -euc '
        run() { sh /mnt/src/ci/in-alpine.sh "$@"; }
        run install /mnt/out
        run stage /mnt/src
        status=0
        echo "::group::command-line tests"
        run cli-tests || status=1
        echo "::endgroup::"
        run header-cost /mnt/out
        for sample in $SAMPLES; do
            for step in "device clean" "simulator clean" "device edit"; do
                echo "::group::native $sample $step"
                run build "$sample" ${step% *} /mnt/out ${step#* } || status=1
                echo "::endgroup::"
            done
        done
        run build Controls device /mnt/out j1 || status=1
        chown -R "$OWNER" /mnt/out
        exit $status'
