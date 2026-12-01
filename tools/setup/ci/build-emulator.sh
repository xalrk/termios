#!/usr/bin/env bash
# Build the command-line runtime for the checks, from this checkout or from
# another branch, while the tools and checks still come from this checkout.
# Usage: build-emulator.sh [REF] [--strace]
#   REF       a branch name; built from origin/REF in a separate worktree
#   --strace  also build a system-call tracing binary (meson -Dlog=strace)
# Writes ISH, ISH_STRACE (with --strace), EMULATOR_REF and EMULATOR_COMMIT to
# $GITHUB_ENV when set, otherwise prints them.
set -euo pipefail

ref="${1:-}"
strace=no
[ "${2:-}" = --strace ] || [ "${1:-}" = --strace ] && strace=yes
[ "$ref" = --strace ] && ref=

if [ -n "$ref" ]; then
    case "$ref" in *[!A-Za-z0-9._/-]*) echo "invalid ref: $ref" >&2; exit 2 ;; esac
    src="$(cd .. && pwd)/emulator-src"
    rm -rf "$src"
    git worktree add --detach "$src" "origin/$ref"
    git -C "$src" submodule update --init --recursive
else
    src="$PWD"
fi

make -C "$src" build-arm64-linux
if [ "$strace" = yes ]; then
    meson setup "$src/build-arm64-strace" "$src" -Dguest_arch=arm64 --buildtype=release -Dlog=strace
    ninja -C "$src/build-arm64-strace" ish
fi

out="ISH=$src/build-arm64-linux/ish
EMULATOR_REF=${ref:-${GITHUB_REF_NAME:-$(git rev-parse --abbrev-ref HEAD)}}
EMULATOR_COMMIT=$(git -C "$src" rev-parse HEAD)"
[ "$strace" = yes ] && out="$out
ISH_STRACE=$src/build-arm64-strace/ish"
if [ -n "${GITHUB_ENV:-}" ]; then
    printf '%s\n' "$out" >> "$GITHUB_ENV"
fi
printf '%s\n' "$out"
