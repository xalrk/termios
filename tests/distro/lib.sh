# Shared helpers for the distro and GUI tests. Source from bash on an AArch64
# Linux runner. Every guest run is bounded by a timeout and recorded; a timeout
# is a result ("hang"), not a harness failure.

REPO="${REPO:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
ISH="${ISH:-$REPO/build-arm64-linux/ish}"
FAKEFSIFY="${FAKEFSIFY:-$REPO/build-arm64-linux/tools/fakefsify}"
OUT="${OUT:-$REPO/out}"
LOGS="$OUT/logs"
RESULTS="$OUT/results.tsv"
mkdir -p "$LOGS"

# Host directory shared into the guest at /mnt/host (read-write).
SHARE="${SHARE:-$OUT/share}"
mkdir -p "$SHARE"

log() { printf '>>> %s\n' "$*" >&2; }

# record AREA ITEM STATUS DETAIL
record() {
    local detail
    detail=$(printf '%s' "$4" | tr '\t\r' '  ' | tr '\n' ' ' | sed 's/  */ /g' | cut -c1-400)
    printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$detail" >>"$RESULTS"
    printf '[%s] %-40s %-6s %s\n' "$1" "$2" "$3" "$detail" >&2
}

# alpine_rootfs_pin: prints "URL SHA256" from app/GuestARM64.xcconfig.
alpine_rootfs_pin() {
    local url sha
    url=$(sed -n 's/^ROOTFS_URL *= *//p' "$REPO/app/GuestARM64.xcconfig")
    sha=$(sed -n 's/^ROOTFS_SHA256 *= *//p' "$REPO/app/GuestARM64.xcconfig")
    case "$url" in http*) ;; *) url="https://$url" ;; esac
    printf '%s %s\n' "$url" "$sha"
}

# fetch URL SHA256 DEST: download over HTTPS and check the SHA-256 (or
# SHA-512 when the digest has 128 hex digits).
fetch() {
    local url="$1" sum="$2" dest="$3"
    if [ ! -f "$dest" ]; then
        curl -fsSL --retry 3 --proto '=https' -o "$dest.part" "$url" || return 1
        mv "$dest.part" "$dest"
    fi
    if [ "${#sum}" -eq 128 ]; then
        printf '%s  %s\n' "$sum" "$dest" | sha512sum -c - >&2 || { rm -f "$dest"; return 1; }
    else
        printf '%s  %s\n' "$sum" "$dest" | sha256sum -c - >&2 || { rm -f "$dest"; return 1; }
    fi
}

# stage_alpine DIR: unpack the pinned, verified Alpine minirootfs into DIR (as
# root, so ownership and modes survive into the fakefs).
stage_alpine() {
    local dir="$1" pin url sha tarball
    pin=$(alpine_rootfs_pin)
    url=${pin% *}
    sha=${pin#* }
    tarball="$OUT/cache/$(basename "$url")"
    mkdir -p "$OUT/cache"
    fetch "$url" "$sha" "$tarball" || return 1
    sudo mkdir -p "$dir"
    sudo tar -xpzf "$tarball" -C "$dir"
    sudo mkdir -p "$dir/mnt/host"
    printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' | sudo tee "$dir/etc/resolv.conf" >/dev/null
}

# make_fakefs STAGEDIR FAKEFS: turn a staged root into a fakefs.
make_fakefs() {
    local stage="$1" fs="$2" tar="$OUT/cache/$(basename "$2").tar"
    rm -rf "$fs"
    sudo tar --numeric-owner -C "$stage" -cf "$tar" .
    sudo chown "$(id -u):$(id -g)" "$tar"
    "$FAKEFSIFY" "$tar" "$fs"
    rm -f "$tar"
}

# guest NAME TIMEOUT SCRIPT: run SCRIPT with /bin/sh in the guest fakefs $FS.
# Output and emulator diagnostics (the CLI sends its kernel log, fd 666, to
# stderr) go to $LOGS/NAME.out, elapsed seconds to $LOGS/NAME.time. Returns the exit status;
# 124 means the timeout fired.
guest() {
    local name="$1" t="$2" script="$3" start end rc
    start=$(date +%s.%N)
    ISH_BIND_MOUNTS="/mnt/host=$SHARE:rw${EXTRA_BINDS:+,$EXTRA_BINDS}" \
        timeout -k 15 "$t" "$ISH" -f "$FS" /bin/sh -c \
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root; $script" \
        </dev/null >"$LOGS/$name.out" 2>&1
    rc=$?
    end=$(date +%s.%N)
    awk -v a="$start" -v b="$end" 'BEGIN{printf "%.2f\n", b-a}' >"$LOGS/$name.time"
    return $rc
}

elapsed() { cat "$LOGS/$1.time" 2>/dev/null || echo "?"; }

# kernel_notes NAME: one line summarising missing/stub syscalls, illegal
# instructions and unsupported futex ops reported by the emulator.
kernel_notes() {
    python3 -I "$REPO/tests/distro/klog-summary.py" "$REPO/kernel/arch/arm64/calls.c" "$LOGS/$1.out" 2>/dev/null
}

# tail_out NAME [N]: last N lines of a guest run's output, one line.
tail_out() {
    grep -vE '^[[:space:]]*$|^(fakefs_bind_mount|create_relative_symlink|GUEST_SHUTDOWN)|(missing|stub) syscall [0-9]+$' "$LOGS/$1.out" 2>/dev/null |
        tail -n "${2:-3}" | tr '\n' ' '
}

# check NAME AREA ITEM TIMEOUT SCRIPT [EXPECT_REGEX]: run and record.
# works: exit 0 (and EXPECT_REGEX found in the output, when given)
# hang: the timeout fired; fails: anything else.
check() {
    local name="$1" area="$2" item="$3" t="$4" script="$5" expect="${6:-}" rc status notes detail
    guest "$name" "$t" "$script"
    rc=$?
    notes=$(kernel_notes "$name")
    if [ $rc -eq 124 ] || [ $rc -eq 137 ]; then
        status=hang
        detail="timeout after ${t}s; last output: $(tail_out "$name" 4)"
    elif [ $rc -eq 0 ] && { [ -z "$expect" ] || grep -Eq "$expect" "$LOGS/$name.out"; }; then
        status=works
        detail="$(elapsed "$name")s; $(tail_out "$name" 2)"
    else
        status=fails
        detail="exit $rc; $(tail_out "$name" 4)"
    fi
    [ -n "$notes" ] && detail="$detail [kernel: $notes]"
    record "$area" "$item" "$status" "$detail"
    [ "$status" = works ]
}

# summary TITLE: print the results table as Markdown (for the job summary).
summary() {
    printf '## %s\n\n| Area | Item | Result | Detail |\n|---|---|---|---|\n' "$1"
    sed 's/|/\\|/g' "$RESULTS" | awk -F'\t' '{printf "| %s | %s | %s | %s |\n", $1, $2, $3, $4}'
    printf '\n'
}
