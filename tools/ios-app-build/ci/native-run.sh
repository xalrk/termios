#!/usr/bin/env bash
# Build every sample natively in an Alpine container (device and simulator).
# Usage: native-run.sh OUT
# Environment: ALPINE_IMAGE (pinned image reference), SAMPLES (default: all).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tool="$(dirname "$here")"
out="$(mkdir -p "$1" && cd "$1" && pwd)"
image="${ALPINE_IMAGE:?set ALPINE_IMAGE}"
samples="${SAMPLES:-Hello Lists Shapes}"

docker run --rm -e SAMPLES="$samples" -e OWNER="$(id -u):$(id -g)" \
    -v "$tool:/mnt/src:ro" -v "$out:/mnt/out" "$image" sh -euc '
        sh /mnt/src/ci/in-alpine.sh install /mnt/out
        sh /mnt/src/ci/in-alpine.sh stage /mnt/src
        status=0
        for sample in $SAMPLES; do
            for variant in device simulator; do
                echo "::group::native $sample $variant"
                sh /mnt/src/ci/in-alpine.sh build "$sample" "$variant" /mnt/out || status=1
                echo "::endgroup::"
            done
        done
        chown -R "$OWNER" /mnt/out
        exit $status'
