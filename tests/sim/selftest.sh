# Guest self-test, run inside Termios by the app's self-test mode (app/SelfTest.m)
# from the workflow .github/workflows/sim-tests.yml. Runs under BusyBox ash.
#
# Every check prints one line:
#
#   CHECK PASS|FAIL|WARN|SKIP|INFO STAGE/NAME: DETAIL
#
# FAIL fails the workflow. WARN is a check whose result depends on the
# environment (network, permissions, location) and is reported without
# failing. INFO lines record a measurement.
# The output of each check is kept in $LOGS/NAME.out and printed after a FAIL
# or WARN. The script exits 1 if any check failed.
#
# The workflow takes a simulator screenshot for each file created in $SHOTS.

D=${SELFTEST_DIR:-/var/tmp/termios-selftest}
LOGS=$D/logs
SHOTS=$D/shots
WORK=$D/work
WWW=$D/www
rm -rf "$LOGS" "$SHOTS" "$WORK" "$WWW"
mkdir -p "$LOGS" "$SHOTS" "$WORK" "$WWW"
cd "$WORK" || exit 1

pass=0 fail=0 warn=0 skip=0 shots=0
STAGE=setup
NET=0
SERVER=

cleanup() {
    [ -n "$SERVER" ] && kill "$SERVER" 2>/dev/null
}
trap cleanup EXIT

now() { cut -d' ' -f1 /proc/uptime; }

stage() {
    STAGE=$1
    echo
    echo "=== stage $1: $2 (uptime $(now))"
}

result() {
    case $1 in
        PASS) pass=$((pass + 1)) ;;
        FAIL) fail=$((fail + 1)) ;;
        WARN) warn=$((warn + 1)) ;;
        SKIP) skip=$((skip + 1)) ;;
        INFO) ;;
    esac
    echo "CHECK $1 $STAGE/$2: $3"
}

# Prints the start of a check's output, indented.
show() {
    [ -s "$LOGS/$1.out" ] || return 0
    head -n "${2:-25}" "$LOGS/$1.out" | sed 's/^/    | /'
}

# run NAME SECONDS COMMAND... runs the command with stdin from /dev/null and
# its stdout and stderr in $LOGS/NAME.out. Sets rc. SECONDS 0 runs it without
# timeout, as the shell itself would (needed for scripts without "#!").
run() {
    _name=$1 _t=$2
    shift 2
    _start=$(now)
    if [ "$_t" = 0 ]; then
        "$@" </dev/null >"$LOGS/$_name.out" 2>&1
    else
        timeout "$_t" "$@" </dev/null >"$LOGS/$_name.out" 2>&1
    fi
    rc=$?
    elapsed=$(awk -v a="$_start" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
}

# status_in RC "A B C"
status_in() {
    for _s in $2; do
        [ "$1" = "$_s" ] && return 0
    done
    return 1
}

# check NAME WANT SECONDS COMMAND...: FAIL unless the exit status is in WANT.
check() {
    _n=$1 _w=$2
    shift 2
    run "$_n" "$@"
    if status_in "$rc" "$_w"; then
        result PASS "$_n" "exit $rc in ${elapsed}s"
    else
        result FAIL "$_n" "exit $rc, expected $_w (${elapsed}s)"
        show "$_n"
    fi
}

# soft NAME WANT SECONDS COMMAND...: like check, but WARN instead of FAIL.
soft() {
    _n=$1 _w=$2
    shift 2
    run "$_n" "$@"
    if status_in "$rc" "$_w"; then
        result PASS "$_n" "exit $rc in ${elapsed}s"
        return 0
    fi
    result WARN "$_n" "exit $rc, expected $_w (${elapsed}s)"
    show "$_n"
    return 1
}

# expect NAME LOG PATTERN [DESCRIPTION]: FAIL unless the log of check LOG
# has a line matching the extended regular expression PATTERN.
expect() {
    if grep -Eq -- "$3" "$LOGS/$2.out" 2>/dev/null; then
        result PASS "$1" "${4:-matches /$3/}"
    else
        result FAIL "$1" "no line matching /$3/ in the output of $2"
        show "$2"
    fi
}

# assert NAME DETAIL COMMAND...: FAIL unless COMMAND succeeds.
assert() {
    _n=$1 _d=$2
    shift 2
    if "$@" >/dev/null 2>&1; then
        result PASS "$_n" "$_d"
    else
        result FAIL "$_n" "$_d: not true"
    fi
}

# Asks the workflow for a screenshot, then gives it time to take one.
shot() {
    shots=$((shots + 1))
    _f=$(printf '%02d-%s' "$shots" "$1")
    : >"$SHOTS/$_f"
    echo "screenshot requested: $_f"
    sleep "${2:-3}"
}

json_ok() {
    if command -v jq >/dev/null 2>&1; then
        jq -e . "$1" >/dev/null 2>&1
    elif command -v python3 >/dev/null 2>&1; then
        python3 -c 'import json, sys; json.load(open(sys.argv[1]))' "$1" 2>/dev/null
    else
        [ "$(head -c 1 "$1")" = "{" ] && tail -n 1 "$1" | grep -q '}$'
    fi
}

# Prints the value of a top-level key of the JSON object in FILE.
json_get() {
    if command -v jq >/dev/null 2>&1; then
        jq -r --arg k "$2" '.[$k] | if type == "string" then . else tojson end' "$1" 2>/dev/null
    else
        grep -F "\"$2\"" "$1" | tail -n 1 |
            sed -n "s/.*\"$2\" *: *\"\\([^\"]*\\)\".*/\\1/p; t; s/.*\"$2\" *: *\\([^,}]*\\).*/\\1/p"
    fi
}

is_png() {
    [ "$(head -c 8 "$1" | od -An -tx1 | tr -d ' \n')" = 89504e470d0a1a0a ]
}

echo "Termios guest self-test"
echo "uptime $(now) s, tty $(tty), pid $$"

# ---------------------------------------------------------------------------
stage boot "the guest boots and a shell runs"

check uname 0 20 uname -a
expect uname-aarch64 uname 'aarch64' "machine is aarch64"
check alpine-release 0 20 cat /etc/alpine-release
expect alpine-version alpine-release '^3\.[0-9]+' "Alpine $(cat /etc/alpine-release 2>/dev/null)"
check echo 0 20 echo hello from the guest
expect echo-output echo '^hello from the guest$'
check id 0 20 id
expect id-root id 'uid=0\(root\)'
# The script's stdin is the session's terminal; stdout and stderr are a pipe.
if [ -t 0 ]; then
    result PASS stdin-isatty "stdin is a terminal"
else
    result FAIL stdin-isatty "stdin of the session is not a terminal"
fi
name=$(tty 2>&1)
case $name in
    /dev/pts/*) result PASS ttyname "tty prints $name" ;;
    *) result FAIL ttyname "tty prints '$name'" ;;
esac
size=$(stty size 2>&1)
case $size in
    [1-9]*' '[1-9]*) result PASS stty-size "rows cols: $size" ;;
    *) result FAIL stty-size "stty size gave '$size'" ;;
esac
echo "terminal details:"
{
    echo "readlink /proc/self/fd/0: $(readlink /proc/self/fd/0 2>&1)"
    echo "stat -L fd 0 (dev ino major minor): $(stat -L -c '%d %i %t %T' /proc/self/fd/0 2>&1)"
    echo "stat of that path: $(stat -c '%d %i %t %T' "$(readlink /proc/self/fd/0)" 2>&1)"
    echo "stty -a: $(stty -a 2>&1 | head -n 1)"
    ls -l /dev/pts 2>&1
} | sed 's/^/    | /'
# The same requests on the terminal opened by name rather than inherited.
pts=/dev/pts/$(ls /dev/pts | head -n 1)
name=$(tty <"$pts" 2>&1)
case $name in
    /dev/pts/*) result PASS ttyname-reopened "tty <$pts prints $name" ;;
    *) result FAIL ttyname-reopened "tty <$pts prints '$name'" ;;
esac
size=$(stty size <"$pts" 2>&1)
case $size in
    [1-9]*' '[1-9]*) result PASS stty-size-reopened "stty size <$pts: $size" ;;
    *) result FAIL stty-size-reopened "stty size <$pts gave '$size'" ;;
esac
check proc-version 0 20 cat /proc/version
check meminfo 0 20 head -n 3 /proc/meminfo
check ps 0 20 ps
shot boot 2

# ---------------------------------------------------------------------------
stage fs "files, pipes and processes"

check dd-urandom 0 60 dd if=/dev/urandom of="$WORK/random.bin" bs=1024 count=1024
assert dev-fuse "/dev/fuse is character device 10:229" test "$(stat -c %t:%T /dev/fuse 2>/dev/null)" = a:e5
assert file-size "1 MiB written" test "$(wc -c <"$WORK/random.bin")" -eq 1048576
check copy 0 60 cp "$WORK/random.bin" "$WORK/copy.bin"
check compare 0 60 cmp "$WORK/random.bin" "$WORK/copy.bin"
check sha256 0 60 sh -c "sha256sum '$WORK/random.bin' '$WORK/copy.bin' | awk '{print \$1}' | uniq | wc -l | grep -qx 1"
check mkdir-tree 0 20 mkdir -p "$WORK/a/b/c/d"
check find 0 20 sh -c "touch '$WORK/a/b/c/d/leaf' && find '$WORK/a' -name leaf | grep -q leaf"
check symlink 0 20 sh -c "ln -s random.bin '$WORK/link' && cmp '$WORK/link' '$WORK/random.bin'"
check hardlink 0 20 sh -c "ln '$WORK/copy.bin' '$WORK/hard' && test \$(stat -c %h '$WORK/copy.bin') = 2"
check rename 0 20 sh -c "mv '$WORK/hard' '$WORK/hard2' && test -f '$WORK/hard2' && ! test -e '$WORK/hard'"
check chmod 0 20 sh -c "chmod 0640 '$WORK/copy.bin' && test \$(stat -c %a '$WORK/copy.bin') = 640"
check unlink 0 20 sh -c "rm '$WORK/copy.bin' && ! test -e '$WORK/copy.bin'"
check pipe-sum 0 60 sh -c "seq 1 1000 | awk '{ s += \$1 } END { print s }' | grep -qx 500500"
check long-pipe 0 60 sh -c "seq 1 100000 | cat | cat | tail -n 1 | grep -qx 100000"
check tar-gzip 0 120 sh -c "tar -czf '$WORK/etc.tgz' -C / etc && mkdir '$WORK/x' && tar -xzf '$WORK/etc.tgz' -C '$WORK/x' && cmp /etc/passwd '$WORK/x/etc/passwd' && cmp /etc/alpine-release '$WORK/x/etc/alpine-release'"
check subshell-loop 0 120 sh -c 'i=0; while [ $i -lt 50 ]; do (i=$((i + 1))); i=$((i + 1)); done; [ $i = 50 ]'
result INFO subshell-loop-time "50 subshells in ${elapsed}s"
check exec-loop 0 120 sh -c 'i=0; while [ $i -lt 50 ]; do /bin/true || exit 1; i=$((i + 1)); done'
result INFO exec-loop-time "50 fork and exec in ${elapsed}s"
check background-kill 0 30 sh -c 'sleep 30 & p=$!; kill $p; wait $p; [ $? = 143 ]'
check signal-trap 0 30 sh -c 'trap "echo caught; exit 0" USR1; kill -USR1 $$; sleep 5; exit 1'
expect signal-trap-output signal-trap '^caught$'
check sleep-1 0 30 sleep 1
case $elapsed in
    1.*|2.0*) result PASS sleep-duration "sleep 1 took ${elapsed}s" ;;
    *) result WARN sleep-duration "sleep 1 took ${elapsed}s" ;;
esac
check proc-stat-cat 0 10 cat /proc/self/stat
show proc-stat-cat 2
check proc-stat-bytewise 0 15 sh -c 'n=$(dd if=/proc/self/stat bs=1 count=100000 2>/dev/null | wc -c); echo "$n bytes"; [ "$n" -lt 100000 ]'
show proc-stat-bytewise 2
check proc-version-read 0 10 sh -c 'read a < /proc/version && echo "$a"'
check regular-file-read 0 10 sh -c 'read a < /etc/alpine-release && echo "$a"'
check proc-self-stat 0 10 sh -c 'read pid rest < /proc/self/stat && [ "$pid" -gt 1 ]'
if [ -e /proc/self/status ]; then
    result INFO proc-self-status "/proc/self/status exists"
else
    result INFO proc-self-status "/proc/self/status is not provided by the kernel"
fi

# ---------------------------------------------------------------------------
stage net "network from the guest (results do not fail the run)"

soft nslookup 0 30 nslookup dl-cdn.alpinelinux.org
soft wget-http 0 60 wget -q -O "$WORK/index.html" http://dl-cdn.alpinelinux.org/alpine/
soft wget-https 0 60 wget -q -O "$WORK/index2.html" https://dl-cdn.alpinelinux.org/alpine/
if soft apk-update 0 300 apk update; then
    NET=1
    soft apk-add-tools 0 300 apk add jq busybox-extras
    soft apk-add-python3 0 900 apk add python3
else
    result SKIP apk-add "no package index"
fi

if command -v python3 >/dev/null 2>&1; then
    # Raw window size of the session terminal: busybox stty treats 0 rows or
    # columns as an error.
    ws=$(python3 -c 'import fcntl, struct, termios; print("rows %d cols %d" % struct.unpack("HHHH", fcntl.ioctl(0, termios.TIOCGWINSZ, bytes(8)))[:2])' 2>&1)
    result INFO winsize "TIOCGWINSZ on the session terminal: $ws"
    attrs=$(python3 -c 'import termios; a = termios.tcgetattr(0); print("iflag %#o oflag %#o cflag %#o lflag %#o ispeed %d ospeed %d" % tuple(a[:6]))' 2>&1)
    result INFO tcgetattr "TCGETS on the session terminal: $attrs"
fi

# A kernel copy and a futex word in a shared mapping past the end of its
# 1-byte file: the host faults there; the app must recover (EFAULT) instead
# of ending (platform/native_fault_app.c).
if command -v python3 >/dev/null 2>&1; then
    past=$(python3 - "$WORK/past-eof" <<'PY' 2>&1
import ctypes, errno, os, sys
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
f = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
os.write(f, b"x")
p = libc.mmap(None, 65536, 3, 1, f, 0)  # PROT_READ|PROT_WRITE, MAP_SHARED
z = os.open("/dev/zero", os.O_RDONLY)
try:
    os.readv(z, [(ctypes.c_char * 1).from_address(p + 32768)])
    read = "no error"
except OSError as e:
    read = errno.errorcode.get(e.errno, str(e.errno))
class timespec(ctypes.Structure):
    _fields_ = [("s", ctypes.c_long), ("ns", ctypes.c_long)]
ctypes.set_errno(0)
r = libc.syscall(98, ctypes.c_void_p(p + 32768), 0, 0, ctypes.byref(timespec(0, 1000000)))  # futex WAIT
futex = errno.errorcode.get(ctypes.get_errno(), "no error") if r < 0 else "no error"
print("read %s futex %s" % (read, futex))
PY
)
    if [ "$past" = "read EFAULT futex EFAULT" ]; then
        result PASS past-eof-fault "$past, and the app is still running"
    else
        result FAIL past-eof-fault "$past (want read EFAULT futex EFAULT)"
    fi
else
    result SKIP past-eof-fault "needs python3 from the network stage"
fi

# Guest code's own accesses on a page wholly past the end of a read-only and
# of a writable over-length shared mapping: a load and a store (the
# interpreter's gadgets), an atomic add and a load across into that page
# (the C helpers' recoverable accessors). Each must give SIGBUS
# (BUS_ADRERR) at the faulting address, as on Linux, twice on the same
# thread, and the app keeps running. A child runs the cases with a SIGBUS
# handler in machine code that steps over the faulting instruction.
# tests/arm64/memory/run-sim-past-eof.sh runs this program on Linux too.
if command -v python3 >/dev/null 2>&1; then
    past=$(python3 - "$WORK/past-eof-gadget" <<'PY' 2>&1
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
libc.sigaction.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p]
HOST = 16384  # a 16 KiB host page holds the file's byte; pages from here on fault
f = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
os.write(f, b"x")
data = (ctypes.c_uint64 * 2)()  # handler: count | si_code << 32, si_addr
words = [0] * 64
words[0:2] = [0x39400000, 0xd65f03c0]  # ldrb w0, [x0]; ret
words[2:4] = [0x39000001, 0xd65f03c0]  # strb w1, [x0]; ret
words[4:6] = [0xb8e10000, 0xd65f03c0]  # ldaddal w1, w0, [x0]; ret
words[6:8] = [0xf9400000, 0xd65f03c0]  # ldr x0, [x0]; ret
# Handler at 0x40 (x1 siginfo, x2 ucontext): pc += 4 in the saved context
# (uc_mcontext.pc at 440), count the signal, keep si_code and si_addr.
words[16:28] = [0xf940dc48, 0x91001108, 0xf900dc48,  # ldr x8, [x2, #440]; add x8, x8, #4; str x8, [x2, #440]
                0x58000000 | (((0x80 - 0x4c) // 4) << 5) | 9,  # ldr x9, =data
                0xb940012a, 0x1100054a, 0xb900012a,  # ldr w10, [x9]; add w10, w10, #1; str w10, [x9]
                0xb940082a, 0xb900052a,  # ldr w10, [x1, #8]; str w10, [x9, #4]
                0xf940082a, 0xf900052a, 0xd65f03c0]  # ldr x10, [x1, #16]; str x10, [x9, #8]; ret
words[32:34] = [ctypes.addressof(data) & 0xffffffff, ctypes.addressof(data) >> 32]
code = libc.mmap(None, 4096, 3, 0x22, -1, 0)  # read-write, private anonymous
ctypes.memmove(code, b"".join(w.to_bytes(4, "little") for w in words), 4 * len(words))
libc.mprotect(code, 4096, 5)  # read and execute: the host flushes its instruction cache
fn = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_uint64)
cases = (("ro-load", 1, 0x00, 32768, 32768), ("rw-load", 3, 0x00, 32768, 32768),
         ("rw-store", 3, 0x08, 32768, 32768), ("rw-atomic", 3, 0x10, 32768, 32768),
         ("rw-cross", 3, 0x18, HOST - 3, HOST))
maps = {prot: libc.mmap(None, 65536, prot, 1, f, 0) for prot in (1, 3)}  # MAP_SHARED
pid = os.fork()
if pid == 0:
    act = (ctypes.c_uint64 * 19)()  # struct sigaction: handler, 128-byte mask, flags, restorer
    act[0] = code + 0x40
    act[17] = 4  # SA_SIGINFO
    libc.sigaction(7, ctypes.byref(act), None)  # SIGBUS
    out, bad = [], 0
    for name, prot, entry, lo, hi in cases:
        p = maps[prot]
        got = []
        for _ in range(2):
            count = data[0] & 0xffffffff
            fn(code + entry)(p + lo)
            if data[0] & 0xffffffff != count + 1:
                got.append("no fault")
                bad += 1
                continue
            at, si_code = data[1] - p, data[0] >> 32
            got.append("SIGBUS code %d at +%d" % (si_code, at))
            if si_code != 2 or not lo <= at <= hi:  # BUS_ADRERR
                bad += 1
        out.append("%s %s" % (name, ", ".join(got)))
    print("%s: %s" % ("ok" if bad == 0 else "FAILED", "; ".join(out)))
    sys.stdout.flush()
    os._exit(0)
_, status = os.waitpid(pid, 0)
if status != 0:
    print("FAILED: the child ended with status %#x" % status)
PY
)
    case $past in
        ok:*) result PASS past-eof-gadget "$past, and the app is still running" ;;
        *) result FAIL past-eof-gadget "$past (want SIGBUS code 2 at the access, twice each)" ;;
    esac
else
    result SKIP past-eof-gadget "needs python3 from the network stage"
fi

# ---------------------------------------------------------------------------
stage cmd "guest commands"

# The hyphenated names are the compatibility names of the termios
# subcommands (docs/GUEST_COMMANDS.md); the checks after this loop use the
# spaced form.
for c in termios termios-info termios-open xdg-open termios-notify termios-keepalive termios-share \
        termios-open-in termios-dialog termios-say termios-haptic termios-shortcut termios-preview \
        termios-install-ipa termios-version; do
    if [ -f "/usr/local/bin/$c" ]; then
        check "help-$c" 0 20 "$c" -h
        [ -s "$LOGS/help-$c.out" ] || result FAIL "help-$c-output" "-h printed nothing"
    else
        result FAIL "present-$c" "/usr/local/bin/$c is missing"
    fi
done

check info 0 30 termios info
if json_ok "$LOGS/info.out"; then
    result PASS info-json "one JSON object"
else
    result FAIL info-json "not valid JSON"
    show info
fi
for key in model system_name system_version app_version app_build physical_memory available_memory \
        processor_count thermal_state low_power_mode battery_level battery_state disk_free disk_total keepalive \
        commands; do
    grep -q "\"$key\"" "$LOGS/info.out" || result FAIL "info-key-$key" "key missing"
done
result INFO info-summary "model=$(json_get "$LOGS/info.out" model) system=$(json_get "$LOGS/info.out" system_version) app=$(json_get "$LOGS/info.out" app_version)"
check info-subcommand 0 30 termios info
check info-to-pipe 0 30 sh -c 'termios info | cat > info-pipe.json && test -s info-pipe.json'
json_ok "$WORK/info-pipe.json" && result PASS info-pipe-json "valid" || result FAIL info-pipe-json "not valid JSON"
check info-to-file 0 30 sh -c 'termios info > info-file.json && test -s info-file.json'
json_ok "$WORK/info-file.json" && result PASS info-file-json "valid" || result FAIL info-file-json "not valid JSON"
check info-no-offload 127 0 sh -c "NO_OFFLOAD=1 /usr/local/bin/termios-info"

check termios-version 0 20 termios version
expect termios-version-output termios-version '^Termios [0-9]'
check termios-version-hyphen 0 20 termios-version
expect termios-version-hyphen-output termios-version-hyphen '^Termios [0-9]'
check termios-help 0 20 termios help
expect termios-help-lists termios-help 'preview'
check termios-unknown 2 20 termios no-such-subcommand
check termios-bare 2 20 termios

check keepalive-status 0 30 termios keepalive status
expect keepalive-status-output keepalive-status '^keep-alive: (on|off)'
check keepalive-usage 2 30 termios keepalive sideways

check haptic 0 20 termios haptic
check haptic-success 0 20 termios haptic success
check haptic-usage 2 20 termios haptic thud

token="selftest-$$-$(date +%s)"
check clipboard-write 0 20 sh -c "printf '%s' '$token' > /dev/clipboard"
check clipboard-read 0 20 cat /dev/clipboard
expect clipboard-roundtrip clipboard-read "^$token\$" "read back what was written"
# A FIFO named as the output file is refused at once, never waited on.
rm -f "$WORK/clip-fifo" && mkfifo "$WORK/clip-fifo"
check clipboard-get-fifo 1 20 termios clipboard get -o "$WORK/clip-fifo"
expect clipboard-get-fifo-says clipboard-get-fifo 'not a regular file' "the refusal says why"
# The null device takes the output (known by its device number) and stays.
check clipboard-get-null 0 20 termios clipboard get -o /dev/null
assert clipboard-get-null-stays "/dev/null is still a character device" test -c /dev/null
# A write-only descriptor needs only clipboard.write: it must not learn the
# clipboard's length (or its text), and closing it unwritten changes nothing.
if command -v python3 >/dev/null 2>&1; then
    check clipboard-writeonly 0 20 python3 -c 'import os
fd = os.open("/dev/clipboard", os.O_WRONLY | os.O_APPEND)
print(os.lseek(fd, 0, os.SEEK_END))
os.close(fd)'
    expect clipboard-writeonly-length clipboard-writeonly '^0$' "write-only: length 0, not the clipboard's"
    check clipboard-after-writeonly 0 20 cat /dev/clipboard
    expect clipboard-writeonly-kept clipboard-after-writeonly "^$token\$" "the clipboard is unchanged"
else
    result SKIP clipboard-writeonly "needs python3"
fi

check open-unsupported-scheme 2 20 termios open foo:bar
check open-javascript 2 20 termios open -a 'javascript:alert(1)'
check open-file-url 2 20 termios open -a file:///etc/passwd
check open-path 2 20 termios open /etc/passwd
check xdg-open-unsupported 2 20 xdg-open foo:bar
check open-subcommand-unsupported 2 20 termios open foo:bar
check open-shortcuts-refused 2 20 termios open -a shortcuts://run-shortcut?name=x
check open-settings-refused 2 20 termios open -a prefs:root=General

check dialog-usage 2 20 termios dialog frobnicate
timeout 30 termios dialog confirm -T 6 "Termios self-test: this alert closes itself" </dev/null >"$LOGS/dialog-timeout.out" 2>&1 &
dialog=$!
sleep 2
shot dialog 2
wait $dialog
rc=$?
if [ $rc = 4 ]; then
    result PASS dialog-timeout "confirm -T 6 exited 4"
else
    result FAIL dialog-timeout "confirm -T 6 exited $rc, expected 4"
    show dialog-timeout
fi
timeout 3 termios dialog confirm "Termios self-test: cancelled by SIGTERM" </dev/null >"$LOGS/dialog-cancel.out" 2>&1
rc=$?
status_in $rc "143 124" && result PASS dialog-cancel "SIGTERM after 3 s gave $rc" ||
    { result FAIL dialog-cancel "exit $rc, expected 143 (128 + SIGTERM)"; show dialog-cancel; }
shot after-dialog 1
# The sheet kinds: refused arguments, then one checkbox sheet that times out
# (one more unanswered dialog; three within a minute would pause dialogs).
check dialog-date-bad 2 20 termios dialog date -d 2026-02-30 "Pick a day"
check dialog-time-bad 2 20 termios dialog time -d 24:00 "Pick a time"
check dialog-counter-bad-range 2 20 termios dialog counter -r 1,2,3 "How many"
check dialog-counter-start-outside 2 20 termios dialog counter -r 1,10 -d 11 "How many"
check dialog-range-only-counter 2 20 termios dialog date -r 1,2 "Pick a day"
check dialog-checkbox-no-options 2 20 termios dialog checkbox "Which?"
timeout 30 termios dialog checkbox -T 6 "Termios self-test: this sheet closes itself" lint unit e2e \
    </dev/null >"$LOGS/dialog-checkbox-timeout.out" 2>&1 &
dialog=$!
sleep 3
shot dialog-checkbox 2
wait $dialog
rc=$?
if [ $rc = 4 ]; then
    result PASS dialog-checkbox-timeout "checkbox sheet -T 6 exited 4"
else
    result FAIL dialog-checkbox-timeout "checkbox sheet -T 6 exited $rc, expected 4"
    show dialog-checkbox-timeout
fi
shot after-dialog-checkbox 1

# Starting audio can take tens of seconds on a simulator without sound output.
soft say 0 60 termios say -n "Termios self-test"
check say-language 0 90 termios say -n -l en-US "Termios"
check say-usage 2 90 termios say -l xx-NOTALANGUAGE "hello"
check say-empty 2 30 termios say -n ""

# termios media: ten seconds of silence as an 8 kHz WAV file.
printf 'RIFF\244\070\001\000WAVEfmt \020\000\000\000\001\000\001\000\100\037\000\000\100\037\000\000\001\000\010\000data\200\070\001\000' \
    >"$WORK/silence.wav"
head -c 80000 /dev/zero | tr '\000' '\200' >>"$WORK/silence.wav"
echo "not audio" >"$WORK/not-audio.wav"
check media-usage 2 20 termios media frobnicate
check media-play-missing 2 20 termios media play "$WORK/no-such.wav"
check media-play-not-audio 2 30 termios media play "$WORK/not-audio.wav"
check media-info-idle 0 20 termios media info
expect media-info-idle-stopped media-info-idle '"state" *: *"stopped"' "nothing loaded"
check media-pause-idle 1 20 termios media pause
# Starting audio can take tens of seconds on a simulator without sound output.
if soft media-play 0 60 termios media play "$WORK/silence.wav"; then
    expect media-play-info media-play '"state" *: *"playing"' "play prints the playing state"
    check media-info-playing 0 20 termios media info
    expect media-info-file media-info-playing 'silence\.wav' "info names the file"
    check media-pause 0 20 termios media pause
    check media-info-paused 0 20 termios media info
    expect media-paused-by-command media-info-paused '"paused_by" *: *"command"' "paused by the command"
    check media-resume 0 30 termios media resume
    check media-info-resumed 0 20 termios media info
    expect media-resumed media-info-resumed '"state" *: *"playing"' "playing again"
    check media-stop 0 20 termios media stop
    check media-info-stopped 0 20 termios media info
    expect media-stopped media-info-stopped '"state" *: *"stopped"' "stopped and cleared"
    check media-stop-again 1 20 termios media stop
    # A second play replaces the first; stop leaves nothing playing.
    check media-play-twice 0 60 sh -c "termios media play '$WORK/silence.wav' && termios media play '$WORK/silence.wav'"
    check media-stop-after-twice 0 20 termios media stop
fi

# termios midi: no instrument here, then the self-test's loopback pair.
check midi-usage 2 20 termios midi frobnicate
check midi-send-bad-hex 2 20 termios midi send 0 9
check midi-send-incomplete 2 20 termios midi send 0 90 3c
check midi-send-running-status 2 20 termios midi send 0 90 3c 64 3e 64
check midi-send-bad-channel 2 20 termios midi send 0 --note 60 --channel 17
check midi-list 0 60 termios midi list --json
expect midi-list-json midi-list '"destinations"' "list --json works"
if grep -q '"sources":\[\]' "$LOGS/midi-list.out"; then
    result PASS midi-list-none "no MIDI source in the simulator, listed without a prompt"
else
    result WARN midi-list-none "the simulator lists MIDI sources: $(head -c 200 "$LOGS/midi-list.out")"
fi
check midi-loopback 0 30 termios midi loopback
expect midi-loopback-made midi-loopback '"source" *: *[0-9]' "the loopback source exists"
check midi-list-loopback 0 30 termios midi list
expect midi-list-loopback-source midi-list-loopback '^source [0-9]+: Termios Loopback' "listed as a source"
expect midi-list-loopback-destination midi-list-loopback '^destination [0-9]+: Termios Loopback' "and a destination"
# Messages sent to the loopback's destination arrive from its source. The
# monitor runs in the foreground, so SIGINT (Ctrl-C) reaches it, from timeout.
(
    sleep 4
    # Three separate hex sends first, each its own command, so a first
    # packet that is dropped shows.
    termios midi send "Termios Loopback" 90 3c 64
    termios midi send "Termios Loopback" 90 3d 64
    termios midi send "Termios Loopback" 90 3e 64
    termios midi send "termios loopback" --note 62 --velocity 90 --channel 2 --ms 100
    termios midi send "Termios Loopback" f0 7d 01 02 f7 f8
) >"$LOGS/midi-sends.out" 2>&1 &
sender=$!
run midi-monitor 20 timeout -s INT 10 termios midi monitor --json "Termios Loopback"
wait $sender
if status_in "$rc" "124 130" && awk -v e="$elapsed" 'BEGIN { exit !(e < 15) }'; then
    result PASS midi-monitor-interrupt "SIGINT ended the monitor: exit $rc after ${elapsed}s"
else
    result FAIL midi-monitor-interrupt "exit $rc after ${elapsed}s, expected 130 (or 124 from timeout) within 15 s"
    show midi-monitor
    show midi-sends
fi
expect midi-monitor-note-on midi-monitor '"bytes":"90 3c 64".*"type":"note-on"' "the first hex note arrived"
expect midi-monitor-note-on-2 midi-monitor '"bytes":"90 3d 64".*"type":"note-on"' "the second hex note arrived"
expect midi-monitor-note-on-3 midi-monitor '"bytes":"90 3e 64".*"type":"note-on"' "the third hex note arrived"
expect midi-monitor-channel midi-monitor '"channel":2' "--channel 2 arrived as channel 2"
expect midi-monitor-note-off midi-monitor '"bytes":"81 3e 00"' "--note ends with note off"
expect midi-monitor-sysex midi-monitor '"bytes":"f0 7d 01 02 f7"' "the System Exclusive arrived whole"
expect midi-monitor-clock midi-monitor '"type":"clock"' "the clock byte arrived"
# The monitor ends when the reader of its pipe is gone.
(
    sleep 4
    termios midi send "Termios Loopback" 90 40 7f
    sleep 2
    termios midi send "Termios Loopback" 90 41 7f
) >"$LOGS/midi-sends-pipe.out" 2>&1 &
sender=$!
check midi-monitor-pipe 0 30 sh -c 'termios midi monitor "Termios Loopback" | head -n 1'
wait $sender
expect midi-monitor-pipe-line midi-monitor-pipe '^[0-9]+	90 40 7f  note-on channel=1 note=64 velocity=127$' \
    "one text line, then the monitor ended with its reader"

check shortcut-usage 2 20 termios shortcut
check share-missing 2 20 termios share "$WORK/does-not-exist"
check open-in-missing 2 20 termios open-in "$WORK/does-not-exist"
check install-ipa-missing 2 20 termios install-ipa "$WORK/does-not-exist.ipa"
check install-ipa-not-zip 2 20 termios install-ipa "$WORK/random.bin"
check preview-bad-scheme 2 20 termios preview ftp://127.0.0.1/

soft location 0 20 head -n 1 /dev/location
if soft keepalive-on 0 30 termios keepalive on; then
    check keepalive-status-on 0 30 termios keepalive status
    expect keepalive-reports-on keepalive-status-on '^keep-alive: on'
    check keepalive-off 0 30 termios keepalive off
fi

# termios preview against a server in the guest.
cat >"$WWW/index.html" <<'EOF'
<!doctype html>
<html><head><title>Termios self-test</title></head>
<body style="font: 32px sans-serif; background: #d8f0d8">
<h1>Served from the guest</h1>
<p><a href="a">a</a> <a href="b">b</a></p>
<script>console.log("hello from the page"); console.error("an error from the page");</script>
</body></html>
EOF
if command -v python3 >/dev/null 2>&1; then
    (cd "$WWW" && exec python3 -m http.server 8000 --bind 127.0.0.1) >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=python3
elif command -v busybox-extras >/dev/null 2>&1; then
    busybox-extras httpd -f -p 127.0.0.1:8000 -h "$WWW" >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=busybox-extras
elif busybox --list | grep -qx httpd; then
    busybox httpd -f -p 127.0.0.1:8000 -h "$WWW" >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=busybox
else
    server=
fi
if [ -z "$server" ]; then
    result FAIL preview-server "no HTTP server available (no network for python3 or busybox-extras)"
else
    up=0
    i=0
    while [ $i -lt 90 ]; do
        if wget -q -O "$WORK/served.html" http://127.0.0.1:8000/ 2>/dev/null; then
            up=1
            break
        fi
        sleep 1
        i=$((i + 1))
    done
    if [ $up = 1 ]; then
        result PASS preview-server "$server serving on 127.0.0.1:8000 after ${i}s"
        # The first two runs separate the options, in case one of them
        # stops the load from finishing.
        check preview-script 0 90 termios preview http://127.0.0.1:8000/ -e 'document.title' -T 30
        expect preview-script-result preview-script '"result" *: *"Termios self-test"' "-e result is document.title"
        show preview-script 3
        check preview-console-only 0 90 termios preview http://127.0.0.1:8000/ -c -T 30
        expect preview-console-only-log preview-console-only '"message" *: *"hello from the page"' "console.log captured"
        show preview-console-only 5
        timeout 90 termios preview http://127.0.0.1:8000/ -s "$WORK/page.png" -e 'document.title' -c -w 4 -T 30 \
            </dev/null >"$LOGS/preview.out" 2>&1 &
        preview=$!
        sleep 3
        shot preview 2
        wait $preview
        rc=$?
        if [ $rc = 0 ]; then
            result PASS preview "exit 0"
        else
            result FAIL preview "exit $rc, expected 0"
        fi
        echo "--- termios preview output"
        cat "$LOGS/preview.out"
        echo "---"
        expect preview-summary preview '"final_url"' "JSON summary printed"
        expect preview-title preview '"title" *: *"Termios self-test"' "title reported"
        expect preview-result preview '"result" *: *"Termios self-test"' "-e result is document.title"
        expect preview-console preview '"message" *: *"hello from the page"' "console.log captured"
        expect preview-console-error preview '"console" *: *"error"' "console.error captured"
        expect preview-snapshot-key preview '"snapshot" *: *"[^"]+"' "snapshot path reported"
        if [ -f "$WORK/page.png" ] && is_png "$WORK/page.png"; then
            result PASS preview-png "$WORK/page.png is a PNG of $(wc -c <"$WORK/page.png") bytes, visible to the guest"
        else
            result FAIL preview-png "$WORK/page.png missing or not a PNG"
            ls -la "$WORK" | sed 's/^/    | /'
        fi
        # termios ocr reads the heading the web view drew into the snapshot.
        if [ -f "$WORK/page.png" ]; then
            check ocr-text 0 60 termios ocr "$WORK/page.png"
            expect ocr-words ocr-text 'Served from the guest' "the heading is recognised as plain text"
            check ocr-json 0 60 termios ocr --json --lang en-US "$WORK/page.png"
            expect ocr-json-lines ocr-json '"confidence"' "--json gives lines with confidence"
            check ocr-stdin 0 60 sh -c "termios ocr --fast - < '$WORK/page.png'"
            expect ocr-stdin-words ocr-stdin 'Served' "stdin with --fast"
        fi
        check ocr-not-image 2 30 sh -c 'echo not an image | termios ocr -'
        check preview-relative 0 90 termios preview http://127.0.0.1:8000/ -s rel.png -e '6 * 7' -T 30
        expect preview-relative-result preview-relative '"result" *: *42' "-e result is 42"
        if [ -f "$WORK/rel.png" ] && is_png "$WORK/rel.png"; then
            result PASS preview-relative-png "relative -s path written in the working directory"
        else
            result FAIL preview-relative-png "$WORK/rel.png missing or not a PNG"
        fi
        check preview-404 1 90 termios preview http://127.0.0.1:8000/missing -e '1' -T 30
        expect preview-404-status preview-404 '"status" *: *404' "status 404 reported"
    else
        result FAIL preview-server "$server did not answer within 90 s"
        show server
    fi
    kill "$SERVER" 2>/dev/null
    SERVER=
fi

# ---------------------------------------------------------------------------
stage suite "tests/guest-commands/run.sh, the command checks kept with the commands"

if [ -f "$D/files/guest-commands.sh" ]; then
    timeout 900 sh "$D/files/guest-commands.sh" "$WORK/guest-commands" </dev/null >"$LOGS/suite.out" 2>&1
    rc=$?
    while IFS= read -r line; do
        case $line in
            PASS\ *|FAIL\ *|SKIP\ *)
                verdict=${line%% *}
                text=${line#* }
                result "$verdict" "$(printf '%s' "${text%% (*}" | tr ' /' '--')" "$text" ;;
        esac
    done <"$LOGS/suite.out"
    if [ $rc = 0 ]; then
        result PASS suite-exit "exit 0: $(tail -n 1 "$LOGS/suite.out")"
    else
        result FAIL suite-exit "exit $rc: $(tail -n 1 "$LOGS/suite.out")"
    fi
else
    result SKIP suite "files/guest-commands.sh was not supplied"
fi

# ---------------------------------------------------------------------------
stage probe "native program NativeProbe.framework"

if [ ! -f /usr/local/bin/native-probe ]; then
    result FAIL probe-present "/usr/local/bin/native-probe is missing: the framework was not found or not registered"
else
    check probe-default 7 180 native-probe
    echo "--- native-probe output"
    cat "$LOGS/probe-default.out"
    echo "---"
    expect probe-rebind probe-default '^native-probe: rebind ok' "verbose rebinding line on stderr"
    expect probe-start probe-default '^native-probe +start$'
    expect probe-argc probe-default '^argc +1$'
    expect probe-env probe-default '^LK_PROBE +1$' "LKNativeEnvironment applied"
    expect probe-environ probe-default '^_NSGetEnviron LK_PROBE +present$'
    expect probe-pipe probe-default '^pipe .* ok$'
    expect probe-socketpair probe-default '^socketpair .* ok$'
    expect probe-marker probe-default '^getsectiondata marker +ok$'
    expect probe-image probe-default '^_dyld_get_image_header\(0\) +is this image'
    expect probe-cwd-file probe-default '^file in cwd .* ok unlink=0$'
    expect probe-threads probe-default '^pthread create/join +ok$'
    expect probe-exit probe-default '^exit +calling exit\(7\) from a secondary thread$'
    if grep -q 'exit(7) returned' "$LOGS/probe-default.out"; then
        result FAIL probe-exit-returned "exit(7) returned to the caller"
    fi
    # exit on a secondary thread leaves the entry thread waiting inside the
    # program: the next native runs still start within seconds (the turn
    # passes 2 s after the run ended at the latest).
    check probe-next-after-exit 2 15 native-probe --bogus
    check rg-after-probe-exit 0 15 rg --version
    expect rg-after-probe-exit-native rg-after-probe-exit 'features:.*-pcre2' "rg after exit on a secondary thread is the native build"

    check probe-return 3 180 native-probe --return
    expect probe-return-line probe-return '^return +returning 3 from main$'
    check probe-exit-main 5 180 native-probe --exit
    check probe-again 7 180 native-probe
    check probe-usage 2 30 native-probe --bogus
    check probe-symbols 0 30 native-probe --symbols exit _exit malloc posix_spawn not_a_real_symbol_xyz
    expect probe-symbol-found probe-symbols '^symbol +malloc: found'
    expect probe-symbol-missing probe-symbols '^symbol +not_a_real_symbol_xyz: not found$'
    show probe-symbols 10
    check probe-heartbeat 0 60 native-probe --heartbeat 5 hb.txt
    expect probe-heartbeat-gap probe-heartbeat '^heartbeat .*largest gap'
    show probe-heartbeat 5
    if [ -f "$WORK/hb.txt" ]; then
        result PASS probe-heartbeat-file "hb.txt visible to the guest with $(wc -l <"$WORK/hb.txt") lines"
    else
        result FAIL probe-heartbeat-file "hb.txt written by the program is not visible in the guest"
    fi
    check probe-no-offload 127 0 sh -c "NO_OFFLOAD=1 /usr/local/bin/native-probe"
fi

# ---------------------------------------------------------------------------
stage rg "native rg (Rg.framework) against the guest's own rg"

# rg_same LABEL ARG...: native rg and the guest's own rg (NO_OFFLOAD=1, the
# placeholder runs /usr/bin/rg) give the same output and exit status.
rg_same() {
    _l=$1
    shift
    run "rg-n-$_l" 60 rg "$@"
    _nrc=$rc _nt=$elapsed
    run "rg-g-$_l" 600 env NO_OFFLOAD=1 rg "$@"
    if [ "$_nrc" = "$rc" ] && cmp -s "$LOGS/rg-n-$_l.out" "$LOGS/rg-g-$_l.out"; then
        result PASS "rg-same-$_l" "rg $*: same output and exit $rc (native ${_nt}s, guest ${elapsed}s)"
    else
        result FAIL "rg-same-$_l" "rg $*: native exit $_nrc, guest exit $rc"
        diff "$LOGS/rg-n-$_l.out" "$LOGS/rg-g-$_l.out" | head -n 20 | sed 's/^/    | /'
    fi
}

# python3 -c "$PTY_RUN" COMMAND...: runs the command with a terminal as its
# stdin, stdout and stderr, and prints what it wrote there.
PTY_RUN='import os, pty, sys
pid, fd = pty.fork()
if pid == 0:
    os.execvp(sys.argv[1], sys.argv[1:])
out = b""
while True:
    try:
        d = os.read(fd, 65536)
    except OSError:
        break
    if not d:
        break
    out += d
_, st = os.waitpid(pid, 0)
sys.stdout.buffer.write(out)
sys.exit(os.waitstatus_to_exitcode(st))'

if [ ! -f /usr/local/bin/rg ]; then
    result SKIP rg "Rg.framework is not embedded in this build"
else
    T=$WORK/rgtree
    mkdir -p "$T/src/deep" "$T/.git" "$T/.hidden" "$T/build"
    printf 'one needle\ntwo\nthree Needle\n' >"$T/src/a.txt"
    printf 'needle again\n' >"$T/src/deep/b.txt"
    printf 'needle hidden\n' >"$T/.hidden/c.txt"
    printf 'needle ignored\n' >"$T/build/d.txt"
    printf 'build/\n' >"$T/.gitignore"
    printf 'needle\000binary\n' >"$T/src/e.bin"
    printf 'fn main() { let needle = "/usr/bin"; }\n' >"$T/src/f.rs"
    # Guest links: the walk skips them, as the guest's rg does without -L.
    ln -s src/a.txt "$T/link.txt"
    ln -s src "$T/srclink"
    cd "$T" || exit 1
    check rg-native 0 60 rg --sort path needle
    show rg-native
    check rg-native-nomatch 1 60 rg --sort path absent-text
    check rg-version 0 30 rg --version
    expect rg-is-native rg-version 'features:.*-pcre2' "the native build (no PCRE2) answers rg"
    [ -x /usr/bin/rg ] || timeout 300 apk add -q ripgrep >"$LOGS/rg-apk.out" 2>&1
    if [ -x /usr/bin/rg ]; then
        rg_same plain --sort path needle
        rg_same hidden --sort path --hidden needle
        rg_same uuu --sort path -uuu needle
        rg_same files --sort path --files
        rg_same glob --sort path -g '*.txt' needle
        # Paths as typed: relative, with "./" and a trailing slash, absolute,
        # a file and a directory, missing (the error names it as typed).
        rg_same typed-rel --sort path needle src
        rg_same typed-dot --sort path needle ./src/
        rg_same typed-abs --sort path needle "$T/src"
        rg_same typed-mixed --sort path needle src/a.txt src/deep .hidden
        rg_same typed-missing --sort path needle nosuch
        rg_same typed-missing-abs --sort path needle "$T/nosuch"
        rg_same link-operand --sort path needle srclink
        # The searches Claude Code's Grep and Glob tools make.
        rg_same cc-content --sort path -n -i needle "$T"
        rg_same cc-context --sort path -n -C 1 needle "$T"
        rg_same cc-after --sort path -n -A 1 needle "$T"
        rg_same cc-before --sort path -n -B 1 two "$T"
        rg_same cc-list --sort path -l needle "$T"
        rg_same cc-list-glob --sort path -l --glob '*.txt' needle "$T"
        rg_same cc-type --sort path -l --type rust needle "$T"
        rg_same cc-count --sort path -c needle "$T"
        rg_same cc-columns --sort path -n --max-columns 500 needle "$T"
        rg_same cc-files-glob --files --sort path --glob '**/*.txt' "$T"
        rg_same cc-files-hidden --files --hidden --sort path "$T"
        rg_same cc-dash-pattern --sort path -n -e -needle "$T"
        rg_same abs-pattern --sort path -n /usr/bin "$T"
        # JSON: the match lines (the summary holds elapsed times).
        run rg-n-json 60 sh -c "rg --sort path --json needle src | grep '\"type\":\"match\"'"
        _nrc=$rc
        run rg-g-json 600 sh -c "NO_OFFLOAD=1 rg --sort path --json needle src | grep '\"type\":\"match\"'"
        if [ "$_nrc" = 0 ] && [ "$rc" = 0 ] && cmp -s "$LOGS/rg-n-json.out" "$LOGS/rg-g-json.out"; then
            result PASS rg-same-json "rg --json: same match objects"
        else
            result FAIL rg-same-json "rg --json: native exit $_nrc, guest exit $rc"
            diff "$LOGS/rg-n-json.out" "$LOGS/rg-g-json.out" | head -n 10 | sed 's/^/    | /'
        fi
        # A shared folder in the searched tree: the mount point is a host
        # link that the walk must enter, as the guest's rg does.
        if [ -d /mnt/Termios ] && mkdir -p /mnt/Termios/rg-selftest 2>/dev/null; then
            printf 'needle shared\n' >/mnt/Termios/rg-selftest/s.txt
            ln -sf s.txt /mnt/Termios/rg-selftest/l.txt
            rg_same shared --sort path needle /mnt
            expect rg-shared-found rg-n-shared '^/mnt/Termios/rg-selftest/s.txt:needle shared$'
            rm -rf /mnt/Termios/rg-selftest
        else
            result SKIP rg-same-shared "/mnt/Termios is not mounted"
        fi
        # Files outside the guest's: native rg finds them missing, as the
        # guest's rg does. The root's database (meta.db) lies on the host one
        # level above the guest's /, so "../" once per component of a guest
        # directory and once more reaches it there, and stops at / in the
        # guest. Routes: a global git excludes file named through "~" (HOME)
        # and by a relative path, and a host link in a shared folder.
        dots() { _d=; _i=0; while [ "$_i" -lt "$1" ]; do _d="$_d../"; _i=$((_i + 1)); done; printf %s "$_d"; }
        depth() { printf '%s' "$1" | tr -cd / | wc -c; }
        H=$WORK/rghome
        mkdir -p "$H"
        _home=$HOME
        export HOME="$H"
        printf '[core]\n\texcludesFile = ~/%smeta.db\n' "$(dots $(($(depth "$H") + 1)))" >"$H/.gitconfig"
        run rg-outside-home 60 rg --debug --sort path needle
        if grep -q 'opened gitignore file: .*meta\.db' "$LOGS/rg-outside-home.out"; then
            result FAIL rg-outside-home "an excludes file above the root (through ~) was opened"
        else
            result PASS rg-outside-home "an excludes file above the root (through ~) stays missing"
        fi
        rg_same outside-home --sort path needle
        printf '[core]\n\texcludesFile = %smeta.db\n' "$(dots $(($(depth "$T") + 1)))" >"$H/.gitconfig"
        run rg-outside-rel 60 rg --debug --sort path needle
        if grep -q 'opened gitignore file: .*meta\.db' "$LOGS/rg-outside-rel.out"; then
            result FAIL rg-outside-rel "an excludes file above the root (relative) was opened"
        else
            result PASS rg-outside-rel "an excludes file above the root (relative) stays missing"
        fi
        rg_same outside-rel --sort path needle
        export HOME="$_home"
        rm -rf "$H"
        # A link in the shared folder that leads out of it. "ln -s" from the
        # guest stores a guest link there as a small regular host file holding
        # the target's text (fs/fake.c fakefs_symlink), not a host link, so
        # native rg reads that text as the ignore file and nothing else: every
        # ignore file it opens must be inside the folder. Host links (made by
        # other apps) are checked by tests/policy/native-contain.c.
        if [ -d /mnt/Termios ] && mkdir -p /mnt/Termios/rg-outside 2>/dev/null; then
            printf 'needle outside\n' >/mnt/Termios/rg-outside/f.txt
            ln -sf ../../Library /mnt/Termios/rg-outside/.ignore
            run rg-outside-link 60 rg --debug --sort path needle /mnt/Termios/rg-outside
            if grep 'opened gitignore file: ' "$LOGS/rg-outside-link.out" |
                    grep -qv 'opened gitignore file: /mnt/Termios/'; then
                result FAIL rg-outside-link "an ignore file outside the shared folder was opened"
                grep 'opened gitignore file: ' "$LOGS/rg-outside-link.out" | head -n 5 | sed 's/^/    | /'
            else
                result PASS rg-outside-link "ignore files opened only inside the shared folder"
            fi
            rg_same outside-link --sort path needle /mnt/Termios/rg-outside
            rm -rf /mnt/Termios/rg-outside
        else
            result SKIP rg-outside-link "/mnt/Termios is not mounted"
        fi
        # Options the native build does not have, and a configuration file:
        # the guest's own rg runs, so the output is the guest's.
        rg_same follow --sort path -L needle
        rg_same pcre2-version --pcre2-version
        run rg-g-version 60 env NO_OFFLOAD=1 rg --version
        run rg-config 60 env RIPGREP_CONFIG_PATH=/dev/null rg --version
        if cmp -s "$LOGS/rg-version.out" "$LOGS/rg-g-version.out"; then
            result INFO rg-fallback-config "both builds print the same --version; not told apart"
        elif cmp -s "$LOGS/rg-config.out" "$LOGS/rg-g-version.out"; then
            result PASS rg-fallback-config "RIPGREP_CONFIG_PATH set: the guest's rg ran"
        else
            result FAIL rg-fallback-config "RIPGREP_CONFIG_PATH set: not the guest's rg"
            show rg-config 5
        fi
    else
        result SKIP rg-compare "no guest rg (apk add ripgrep failed)"
    fi

    # Colour and layout on a terminal, as the guest's rg gives them.
    if command -v python3 >/dev/null 2>&1 && [ -x /usr/bin/rg ]; then
        for t in xterm-256color dumb; do
            run "rg-n-pty-$t" 60 python3 -c "$PTY_RUN" env TERM=$t rg --sort path needle
            _nrc=$rc
            run "rg-g-pty-$t" 600 python3 -c "$PTY_RUN" env TERM=$t NO_OFFLOAD=1 rg --sort path needle
            if [ "$_nrc" = 0 ] && [ "$rc" = 0 ] && cmp -s "$LOGS/rg-n-pty-$t.out" "$LOGS/rg-g-pty-$t.out"; then
                result PASS "rg-same-pty-$t" "on a terminal with TERM=$t: same output"
            else
                result FAIL "rg-same-pty-$t" "on a terminal with TERM=$t: native exit $_nrc, guest exit $rc"
                diff "$LOGS/rg-n-pty-$t.out" "$LOGS/rg-g-pty-$t.out" | head -n 10 | cat -v | sed 's/^/    | /'
            fi
        done
        esc=$(printf '\033')
        if grep -q "$esc\[" "$LOGS/rg-n-pty-xterm-256color.out"; then
            result PASS rg-colour "colour on a terminal"
        else
            result FAIL rg-colour "no colour on a terminal with TERM=xterm-256color"
        fi
        run rg-n-pty-nocolor 60 python3 -c "$PTY_RUN" env TERM=xterm-256color NO_COLOR=1 rg --sort path needle
        if [ "$rc" = 0 ] && ! grep -q "$esc\[" "$LOGS/rg-n-pty-nocolor.out"; then
            result PASS rg-no-color "NO_COLOR=1: no colour"
        else
            result FAIL rg-no-color "NO_COLOR=1: exit $rc, colour codes present"
        fi
    else
        result SKIP rg-colour "needs python3 and the guest's rg"
    fi

    # Two at once: the second waits for the first instead of failing.
    rg --sort path needle >"$LOGS/rg-two-a.out" 2>&1 </dev/null &
    p1=$!
    rg --sort path needle >"$LOGS/rg-two-b.out" 2>&1 </dev/null &
    p2=$!
    rg --sort path needle >"$LOGS/rg-two-c.out" 2>&1 </dev/null
    rc3=$?
    wait $p1; rc1=$?
    wait $p2; rc2=$?
    if [ "$rc1$rc2$rc3" = 000 ] && cmp -s "$LOGS/rg-two-a.out" "$LOGS/rg-native.out" &&
            cmp -s "$LOGS/rg-two-b.out" "$LOGS/rg-native.out" && cmp -s "$LOGS/rg-two-c.out" "$LOGS/rg-native.out"; then
        result PASS rg-three-at-once "three at once: exit 0 and the same output"
    else
        result FAIL rg-three-at-once "three at once: exits $rc1 $rc2 $rc3"
        show rg-two-a 5
        show rg-two-b 5
    fi
    # A pipeline of two: neither waits for the other for good.
    check rg-pipeline 0 60 sh -c 'rg --sort path needle | rg needle'
    grep needle "$LOGS/rg-native.out" >"$LOGS/rg-native-lines.out"
    if cmp -s "$LOGS/rg-pipeline.out" "$LOGS/rg-native-lines.out"; then
        result PASS rg-pipeline-output "rg | rg: the first one's lines"
    else
        result FAIL rg-pipeline-output "rg | rg gave other output"
        show rg-pipeline 5
    fi
    # Three at once, five times over, then rg is still the native build: no
    # turn is lost when runs end close together.
    ok=0
    _ti=1
    while [ $_ti -le 5 ]; do
        timeout 60 rg --sort path needle >"$LOGS/rg-3x-a.out" 2>&1 </dev/null &
        _pa=$!
        timeout 60 rg --sort path needle >"$LOGS/rg-3x-b.out" 2>&1 </dev/null &
        _pb=$!
        timeout 60 rg --sort path needle >"$LOGS/rg-3x-c.out" 2>&1 </dev/null
        _rc=$?
        wait $_pa; _ra=$?
        wait $_pb; _rb=$?
        if [ "$_ra$_rb$_rc" = 000 ] && cmp -s "$LOGS/rg-3x-a.out" "$LOGS/rg-native.out" &&
                cmp -s "$LOGS/rg-3x-b.out" "$LOGS/rg-native.out" && cmp -s "$LOGS/rg-3x-c.out" "$LOGS/rg-native.out"; then
            ok=$((ok + 1))
        else
            result INFO "rg-three-at-once-$_ti" "exits $_ra $_rb $_rc"
        fi
        _ti=$((_ti + 1))
    done
    if [ $ok = 5 ]; then
        result PASS rg-three-at-once-x5 "three at once, five times: exit 0 and the same output"
    else
        result FAIL rg-three-at-once-x5 "three at once: $ok of 5 rounds right"
    fi
    check rg-after-three 0 60 rg --version
    if cmp -s "$LOGS/rg-after-three.out" "$LOGS/rg-version.out"; then
        result PASS rg-after-three-native "native rg runs after three at once"
    else
        result FAIL rg-after-three-native "rg --version after three at once is not the native build's"
    fi
    # rg needle | rg needle, ten times (sorted, so the output can be compared):
    # each returns, with the same output.
    ok=0
    _ti=1
    while [ $_ti -le 10 ]; do
        run "rg-pipe-$_ti" 60 sh -c 'rg --sort path needle . | rg needle'
        if [ "$rc" = 0 ] && [ -s "$LOGS/rg-pipe-$_ti.out" ] && cmp -s "$LOGS/rg-pipe-$_ti.out" "$LOGS/rg-pipe-1.out"; then
            ok=$((ok + 1))
        else
            result INFO "rg-pipe-$_ti" "exit $rc after ${elapsed}s"
        fi
        _ti=$((_ti + 1))
    done
    if [ $ok = 10 ]; then
        result PASS rg-pipe-x10 "rg needle | rg needle: 10 of 10 returned with the same output"
    else
        result FAIL rg-pipe-x10 "rg needle | rg needle: $ok of 10 right"
    fi

    # Ctrl-C (SIGINT) while rg reads a pipe that never ends, then rg again in
    # the same app: the interrupted one ends at its next write.
    check rg-interrupted 130 60 sh -c '(while :; do echo needle; sleep 0.05; done) | timeout -s INT 1 rg --line-buffered needle'
    result INFO rg-interrupted-time "returned after ${elapsed}s"
    # Nine times more: the guest thread of a cancelled run logs and tears
    # down while the run's own thread gives descriptors 0-2 back, in an order
    # that differs from run to run.
    for _ri in 1 2 3 4 5 6 7 8 9; do
        check "rg-interrupted-$_ri" 130 60 sh -c '(while :; do echo needle; sleep 0.05; done) | timeout -s INT 1 rg --line-buffered needle'
    done
    # Twenty times a second native run at once after the interrupt: it gets
    # the turn only after the cancelled run's thread has left the image, so
    # the image's data is never put back under that thread.
    ok=0
    _ri=1
    while [ $_ri -le 20 ]; do
        run "rg-next-after-interrupt-$_ri" 90 sh -c '(while :; do echo needle; sleep 0.05; done) | timeout -s INT 1 rg --line-buffered needle >/dev/null; rg --version'
        if [ "$rc" = 0 ] && cmp -s "$LOGS/rg-next-after-interrupt-$_ri.out" "$LOGS/rg-version.out"; then
            ok=$((ok + 1))
        else
            show "rg-next-after-interrupt-$_ri" 5
        fi
        _ri=$((_ri + 1))
    done
    if [ $ok = 20 ]; then
        result PASS rg-next-after-interrupt "native rg --version right after Ctrl-C, 20 of 20"
    else
        result FAIL rg-next-after-interrupt "native rg --version right after Ctrl-C, $ok of 20"
    fi
    check rg-after-interrupt 0 90 rg --version
    if cmp -s "$LOGS/rg-after-interrupt.out" "$LOGS/rg-version.out"; then
        result PASS rg-after-interrupt-native "native rg runs again after Ctrl-C (waited ${elapsed}s)"
    else
        result FAIL rg-after-interrupt-native "rg --version after Ctrl-C is not the native build's"
        show rg-after-interrupt 5
    fi
    check rg-search-after-interrupt 0 60 rg --sort path needle
    if cmp -s "$LOGS/rg-search-after-interrupt.out" "$LOGS/rg-native.out"; then
        result PASS rg-search-after-interrupt-output "same output as before Ctrl-C"
    else
        result FAIL rg-search-after-interrupt-output "other output after Ctrl-C"
    fi

    # Fresh data: the program's state does not carry over between runs.
    ok=0
    i=0
    while [ $i -lt 20 ]; do
        run rg-repeat 60 rg --sort path needle
        if [ $rc = 0 ] && cmp -s "$LOGS/rg-repeat.out" "$LOGS/rg-native.out"; then
            ok=$((ok + 1))
        else
            cp "$LOGS/rg-repeat.out" "$LOGS/rg-repeat-bad.out"
        fi
        i=$((i + 1))
    done
    if [ $ok = 20 ]; then result PASS rg-repeat "20 runs in a row, same output"
    else
        result FAIL rg-repeat "$ok of 20 runs gave the first run's output"
        diff "$LOGS/rg-native.out" "$LOGS/rg-repeat-bad.out" | head -n 10 | sed 's/^/    | /'
    fi

    # Speed on a larger tree: the guest's /usr.
    if [ -x /usr/bin/rg ]; then
        run rg-n-usr 120 rg -c --no-messages zzqqxx-no-match /usr
        _nt=$elapsed
        run rg-g-usr 300 env NO_OFFLOAD=1 rg -c --no-messages zzqqxx-no-match /usr
        [ $rc = 124 ] && elapsed="more than 300"
        result INFO rg-speed "search of /usr: native ${_nt}s, guest ${elapsed}s"
    fi

    # Ctrl-C in the middle of a long search that writes nothing: a tree of
    # 2000 small files and 80 sparse 64 MB files (NUL lines with --null-data),
    # with a pattern that never matches. The next rg must not wait for the
    # cancelled one: it runs at once, as the guest's rg while the cancelled
    # one goes on, or as the native build (a guest without rg waits for it).
    # The cancelled run's file calls fail from the interrupt on, so it ends
    # within a few files and the native build is back within 10 s.
    _q=$WORK/rg-quiet
    _d=0
    while [ $_d -lt 40 ]; do
        mkdir -p "$_q/d$_d"
        _f=0
        while [ $_f -lt 50 ]; do
            printf 'line one\nline two\n' >"$_q/d$_d/f$_f.txt"
            _f=$((_f + 1))
        done
        truncate -s 64M "$_q/d$_d/big-a.bin" 2>/dev/null
        truncate -s 64M "$_q/d$_d/big-b.bin" 2>/dev/null
        _d=$((_d + 1))
    done
    check rg-quiet-interrupted 130 60 timeout -s INT 1 rg -j1 -c --null-data zzqqxx-no-match "$_q"
    _q0=$(now)
    _want=0
    check rg-next-after-quiet "$_want" 30 rg --version
    _t=$elapsed
    if awk -v t="$_t" 'BEGIN { exit !(t < 5) }'; then
        result PASS rg-next-after-quiet-time "rg --version after a cancelled quiet search returned in ${_t}s"
    else
        result FAIL rg-next-after-quiet-time "rg --version after a cancelled quiet search took ${_t}s, limit 5 s"
    fi
    if cmp -s "$LOGS/rg-next-after-quiet.out" "$LOGS/rg-version.out"; then
        result INFO rg-next-after-quiet-build "native: the cancelled search had already ended"
    else
        result INFO rg-next-after-quiet-build "guest's build or none: the cancelled search was still going"
    fi
    # The native build again within 10 s of the interrupt.
    _back=no
    while awk -v a="$_q0" -v b="$(now)" 'BEGIN { exit !(b - a < 10) }'; do
        run rg-native-again 10 rg --version
        if cmp -s "$LOGS/rg-native-again.out" "$LOGS/rg-version.out"; then
            _back=yes
            break
        fi
        sleep 0.5
    done
    _t=$(awk -v a="$_q0" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
    if [ $_back = yes ]; then
        result PASS rg-native-after-quiet "native rg back ${_t}s after the cancelled quiet search"
    else
        result FAIL rg-native-after-quiet "native rg not back within 10 s of the cancelled quiet search"
    fi
    if [ -f /usr/local/bin/native-probe ]; then
        check rg-probe-after-quiet 3 180 native-probe --return
    fi
    rm -rf "$_q"

    # Nothing native may still hold the turn when the stage ends: rg is the
    # native build again within 60 s, or later stages would fail with 125.
    _q0=$(now)
    _back=no
    while awk -v a="$_q0" -v b="$(now)" 'BEGIN { exit !(b - a < 60) }'; do
        run rg-turn-free 30 rg --version
        if cmp -s "$LOGS/rg-turn-free.out" "$LOGS/rg-version.out"; then
            _back=yes
            break
        fi
        sleep 1
    done
    if [ $_back = yes ]; then
        result PASS rg-turn-free-at-end "the native turn is free at the end of the rg stage"
    else
        result FAIL rg-turn-free-at-end "a native program still holds the turn 60 s after the rg stage's last check"
    fi
    cd "$WORK" || exit 1
fi

# ---------------------------------------------------------------------------
stage doctor "termios selftest --quick, the app's own device self-test"

if termios help 2>/dev/null | grep -q selftest; then
    rm -f /root/termios-selftest-*.txt /root/termios-selftest-*.json
    # stdin stays the terminal, so the terminal checks can run.
    _start=$(now)
    timeout 900 termios selftest --quick >"$LOGS/doctor.out" 2>&1
    rc=$?
    elapsed=$(awk -v a="$_start" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
    report=$(ls -t /root/termios-selftest-*.txt 2>/dev/null | head -n 1)
    if [ -n "$report" ]; then
        result INFO doctor-exit "exit $rc in ${elapsed}s; $(grep '^summary' "$report")"
        awk '$1 ~ /^(PASS|FAIL|WARN|SKIP|INFO)$/ { s = $1; id = $2; $1 = ""; $2 = ""; sub(/^ +/, ""); print s "\t" id "\t" $0 }' \
            "$report" >"$LOGS/doctor-checks.tsv"
        while IFS='	' read -r verdict id detail; do
            result "$verdict" "$id" "$detail"
        done <"$LOGS/doctor-checks.tsv"
        echo "--- $report"
        cat "$report"
        echo "---"
        mkdir -p "$D/reports"
        cp /root/termios-selftest-*.txt /root/termios-selftest-*.json "$D/reports/" 2>/dev/null
        run doctor-resume 600 termios selftest --resume --quick
        if [ $rc = 0 ]; then result PASS doctor-resume "exit 0 in ${elapsed}s: $(tail -n 1 "$LOGS/doctor-resume.out")"
        else result FAIL doctor-resume "exit $rc after ${elapsed}s"; show doctor-resume 10; fi
        mkdir -p "$D/reports/resume"
        cp /root/termios-selftest-*.txt /root/termios-selftest-*.json "$D/reports/resume/" 2>/dev/null
    else
        result FAIL doctor "exit $rc after ${elapsed}s and no report in /root"
        show doctor 40
    fi
else
    result SKIP doctor "this build has no termios selftest"
fi

# ---------------------------------------------------------------------------
stage cancel "cancelling a native program (the next run waits for it to end)"

if [ -f /usr/local/bin/native-probe ]; then
    # The doctor stage may already have cancelled the probe once.
    check probe-sigterm "143 124 125" 4 native-probe --sleep 20
    if [ $rc = 125 ]; then
        result INFO probe-sigterm-refused "already refused: an earlier stage cancelled the probe"
    else
        case $elapsed in
            [3-5].*) result PASS probe-sigterm-time "returned ${elapsed}s after start (timeout 4 s)" ;;
            *) result FAIL probe-sigterm-time "returned ${elapsed}s after start (timeout 4 s)" ;;
        esac
    fi
    show probe-sigterm 8
    # The cancelled probe keeps sleeping (its output now goes nowhere); the
    # next run waits for it to end, then runs.
    check probe-after-cancel 3 40 native-probe --return
    result INFO probe-after-cancel-wait "ran after ${elapsed}s"
fi

# ---------------------------------------------------------------------------
stage waits "sleeps, signals, timeouts, CPU time and exits, on the host's own wait and clock calls"

# The kernel waits and reads CPU clocks through calls of the host system, and
# some of those paths exist only on Apple systems, so the simulator is where
# they run. Every wait here is bounded; a result outside a bound is a WARN
# until the bounds have been seen on a few runs.

# The seconds since START (an uptime from now), with two decimals.
since() { awk -v a="$1" -v b="$(now)" 'BEGIN { printf "%.2f", b - a }'; }
# Whether A <= B for decimal numbers.
le() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a <= b) }'; }
# Whether process PID has ended (gone, or a zombie waiting to be reaped).
ended() {
    [ -r "/proc/$1/stat" ] || return 0
    [ "$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)" = Z ]
}
# gone_within NAME PID SECONDS WHAT: WARN unless PID ends within SECONDS;
# reaps it, so its status is in $rc.
gone_within() {
    _start=$(now)
    while ! ended "$2" && le "$(since "$_start")" "$(($3 + 2))"; do sleep 0.05; done
    _took=$(since "$_start")
    if ended "$2"; then
        wait "$2" 2>/dev/null
        rc=$?
        if le "$_took" "$3"; then result PASS "$1" "$4 ended in ${_took}s (status $rc)"
        else result WARN "$1" "$4 ended only after ${_took}s, more than $3 s (status $rc)"; fi
    else
        result WARN "$1" "$4 still running after ${_took}s"
        kill -KILL "$2" 2>/dev/null
        wait "$2" 2>/dev/null
        rc=$?
    fi
}

sleep infinity &
p=$!
sleep 3
if ended "$p"; then
    wait "$p" 2>/dev/null
    result WARN sleep-infinity "sleep infinity ended within 3 s (status $?)"
else
    result PASS sleep-infinity "sleep infinity still sleeps after 3 s"
    kill "$p"
    gone_within sleep-infinity-kill "$p" 1 "sleep infinity, sent SIGTERM,"
fi

# A program started in the background from a script ignores SIGINT (the
# shell sets that), so SIGINT needs a program that resets it first.
for sig in TERM HUP; do
    sleep 100 &
    p=$!
    sleep 0.5
    kill -"$sig" "$p"
    gone_within "sleep-sig$sig" "$p" 1 "sleep 100, sent SIG$sig,"
done
if command -v python3 >/dev/null 2>&1; then
    python3 -c 'import os, signal; signal.signal(signal.SIGINT, signal.SIG_DFL); os.execvp("sleep", ["sleep", "100"])' &
    p=$!
    sleep 2
    kill -INT "$p"
    gone_within sleep-sigINT "$p" 1 "sleep 100, sent SIGINT,"
else
    result SKIP sleep-sigINT "no python3 to start a program that takes SIGINT"
fi

# A read that waits on a pipe no one writes to: the shell holds the FIFO's
# write end open, so cat neither reads nor sees its end.
rm -f "$WORK/never"
# A failed redirection of exec would end this shell, so a subshell tries it
# first.
if mkfifo "$WORK/never" && (exec 3<>"$WORK/never") 2>/dev/null; then
    exec 3<>"$WORK/never"
    for sig in TERM HUP; do
        cat "$WORK/never" >/dev/null &
        p=$!
        sleep 0.5
        if ended "$p"; then
            wait "$p" 2>/dev/null
            result WARN "pipe-read-sig$sig" "cat ended by itself (status $?) before the signal"
            continue
        fi
        kill -"$sig" "$p"
        gone_within "pipe-read-sig$sig" "$p" 1 "cat waiting on a pipe, sent SIG$sig,"
    done
    exec 3>&-
else
    result WARN pipe-read "could not open a FIFO in $WORK"
fi
rm -f "$WORK/never"

# timeout: BusyBox's sends SIGTERM after the time; it then exits with the
# program's status, 143, or with 124 where it follows coreutils.
_start=$(now)
timeout 2 sleep 10
rc=$?
_took=$(since "$_start")
case $rc in
    124 | 143) result PASS timeout-status "timeout 2 sleep 10: exit $rc" ;;
    *) result WARN timeout-status "timeout 2 sleep 10: exit $rc, expected 124 or 143" ;;
esac
if le 1.5 "$_took" && le "$_took" 4; then result PASS timeout-time "returned after ${_took}s (2 s asked)"
else result WARN timeout-time "returned after ${_took}s, expected 1.5 to 4 s"; fi

# CPU time: a shell loop that runs for about a second of wall time, then the
# user and system time of the shell that ran it, from its /proc/PID/stat and
# from times.
sh -c 'read -r start _ </proc/uptime
end=$(awk -v s="$start" "BEGIN { print s + 1 }")
i=0
while :; do
    i=$((i + 1))
    if [ $((i % 500)) = 0 ]; then
        read -r up _ </proc/uptime
        awk -v u="$up" -v e="$end" "BEGIN { exit !(u >= e) }" && break
    fi
done
read -r stat </proc/$$/stat
set -- ${stat##*) }
echo "loops $i utime ${12} stime ${13}"' >"$LOGS/cpu-loop.out" 2>&1
read -r _ loops _ utime _ stime <"$LOGS/cpu-loop.out"
case "$utime$stime" in
    *[!0-9]* | "") result WARN cpu-time "no reading: $(head -c 200 "$LOGS/cpu-loop.out")" ;;
    *)
        # Clock ticks of 1/100 s; the loop ran for about a second.
        if [ "$utime" -ge 10 ] && [ $((utime + stime)) -le 300 ]; then
            result PASS cpu-time "a busy second: ${utime} ticks user, ${stime} system ($loops loops)"
        else
            result WARN cpu-time "a busy second: ${utime} ticks user, ${stime} system ($loops loops); expected 10 to 300 in all, mostly user"
        fi
        ;;
esac
result INFO cpu-times "times: $(times | tr '\n' ' ')"

read -r up1 _ </proc/uptime
d1=$(date +%s)
sleep 3
read -r up2 _ </proc/uptime
d2=$(date +%s)
du=$(awk -v a="$up1" -v b="$up2" 'BEGIN { printf "%.2f", b - a }')
dd=$((d2 - d1))
if le 2.5 "$du" && le "$du" 5 && le "$(awk -v a="$du" -v b="$dd" 'BEGIN { d = a - b; print d < 0 ? -d : d }')" 1.1; then
    result PASS clocks "sleep 3: /proc/uptime advanced ${du}s, date ${dd}s"
else
    result WARN clocks "sleep 3: /proc/uptime advanced ${du}s, date ${dd}s; expected about 3 for both"
fi

# A process with several threads, each blocked in a sleep, ends promptly:
# by exiting, and by a signal.
if command -v python3 >/dev/null 2>&1; then
    run threads-exit 60 python3 -c 'import threading, time
for _ in range(4):
    threading.Thread(target=time.sleep, args=(60,), daemon=True).start()
time.sleep(0.5)
print("exiting at", open("/proc/uptime").read().split()[0], flush=True)'
    _at=$(sed -n 's/^exiting at //p' "$LOGS/threads-exit.out")
    _done=$(now)
    if [ "$rc" != 0 ] || [ -z "$_at" ]; then
        result WARN threads-exit "exit $rc after ${elapsed}s"; show threads-exit
    elif le "$(awk -v a="$_at" -v b="$_done" 'BEGIN { print b - a }')" 2; then
        result PASS threads-exit "4 sleeping threads: the process ended $(awk -v a="$_at" -v b="$_done" 'BEGIN { printf "%.2f", b - a }')s after its last line"
    else
        result WARN threads-exit "4 sleeping threads: the process ended $(awk -v a="$_at" -v b="$_done" 'BEGIN { printf "%.2f", b - a }')s after its last line, more than 2 s"
    fi
    python3 -c 'import threading, time
for _ in range(4):
    threading.Thread(target=time.sleep, args=(60,), daemon=True).start()
time.sleep(60)' &
    p=$!
    sleep 3
    kill -TERM "$p"
    gone_within threads-sigTERM "$p" 2 "python3 with 4 sleeping threads, sent SIGTERM,"
else
    result SKIP threads-exit "no python3 for a program with threads"
fi

# Nothing left behind: no zombie children of this shell, and no kernel line
# about threads that would not end.
zombies=$(cat /proc/[0-9]*/stat 2>/dev/null | sed 's/.*) //' | awk -v p=$$ '$1 == "Z" && $2 == p' | wc -l)
if [ "$zombies" = 0 ]; then result PASS no-zombies "no zombie children of the test shell"
else result WARN no-zombies "$zombies zombie children of the test shell"; fi
if dmesg >"$LOGS/waits-dmesg.out" 2>&1; then
    if grep -E 'SAFETY-VALVE|did not end' "$LOGS/waits-dmesg.out" >"$LOGS/waits-valve.out"; then
        result WARN kernel-log "$(wc -l <"$LOGS/waits-valve.out") kernel lines about threads that would not end"
        show waits-valve 10
    else
        result PASS kernel-log "no SAFETY-VALVE or 'did not end' line in the kernel log"
    fi
else
    result SKIP kernel-log "dmesg cannot be read here"
fi

# ---------------------------------------------------------------------------
stage web "the web driver, secrets, downloads and installs, against a page served in the guest"

# A copy of the test page of tests/guest-commands/run.sh, served on
# 127.0.0.1:8765. "wanted" in a FAIL detail is the expected behaviour.
RW=$WORK/web
mkdir -p "$RW"
cat >"$RW/index.html" <<'HTML'
<!doctype html>
<title>Termios test page</title>
<h1>Test page</h1>
<form id="f"><input name="name" id="name"> <select id="color"><option>red</option><option>blue</option></select>
<button id="go">Greet</button></form>
<p id="out"></p>
<script>
f.onsubmit = function (e) {
    e.preventDefault();
    out.textContent = 'Hello, ' + f.name.value + ' in ' + color.value;
    window.submitted = (window.submitted || 0) + 1;
};
</script>
HTML
U=http://127.0.0.1:8765/index.html
# value KEY LOG: a top-level value from the last JSON line of a check's log.
value() { grep '^{' "$LOGS/$2.out" | tail -n 1 | jq -r --arg k "$1" '.[$k] | if type == "string" then . else tojson end' 2>/dev/null; }

if ! command -v python3 >/dev/null 2>&1 || ! command -v jq >/dev/null 2>&1; then
    result SKIP web "needs python3 and jq from the network stage"
else
    (cd "$RW" && exec python3 -m http.server 8765 --bind 127.0.0.1) >"$LOGS/web-server.out" 2>&1 &
    SERVER=$!
    i=0
    until wget -q -O /dev/null "$U" 2>/dev/null || [ $i -ge 90 ]; do sleep 1; i=$((i + 1)); done
    result INFO web-server "python3 answered after ${i}s"

    # Same-document navigations (a hash change, history.back) return at once.
    check web-open-loopback 0 60 termios web open --headless "$U"
    run web-goto-hash 60 termios web goto "$U#x"
    if [ $rc = 0 ] && [ "${elapsed%.*}" -lt 10 ]; then result PASS web-hash-goto-returns "exit 0 in ${elapsed}s"
    else result FAIL web-hash-goto-returns "exit $rc after ${elapsed}s; wanted 0 at once"; show web-goto-hash 3; fi
    check web-pushstate 0 30 termios web eval 'history.pushState({},"","/a");1'
    run web-back-after-pushstate 60 termios web back
    if [ $rc = 0 ] && [ "${elapsed%.*}" -lt 10 ]; then result PASS web-back-after-pushstate "exit 0 in ${elapsed}s"
    else result FAIL web-back-after-pushstate "exit $rc after ${elapsed}s; wanted 0 at once"; show web-back-after-pushstate 3; fi

    # A navigation the policy blocks fails at once with navigation-failed.
    if soft web-open-public-session 0 60 termios web open --headless --session p https://example.com/; then
        run web-goto-blocked 60 termios web --session p goto "$U"
        if [ $rc != 0 ] && [ "${elapsed%.*}" -lt 10 ] && grep -q 'navigation-failed\|blocked' "$LOGS/web-goto-blocked.out"; then
            result PASS web-blocked-goto-fails-fast "exit $rc in ${elapsed}s: $(value error web-goto-blocked)"
        else
            result FAIL web-blocked-goto-fails-fast "exit $rc after ${elapsed}s, error $(value error web-goto-blocked); wanted navigation-failed at once"
            show web-goto-blocked 3
        fi

        # A public page cannot reach loopback through the name "localhost.".
        run web-set-localhost-dot 30 termios web --session p eval 'location.href="http://localhost.:8765/index.html";1'
        sleep 2
        run web-href-localhost-dot 30 termios web --session p eval location.href
        href=$(value result web-href-localhost-dot)
        case $href in
            *example.com*) result PASS web-public-to-localhost-dot-blocked "public page stayed on $href" ;;
            *) result FAIL web-public-to-localhost-dot-blocked "public page reached $href" ;;
        esac
        show web-href-localhost-dot 2

        # Records whether an https page can fetch a loopback address (no verdict).
        before=$(wc -l <"$LOGS/web-server.out")
        run web-public-loopback-fetch 30 termios web --session p eval 'fetch("http://127.0.0.1:8765/index.html",{mode:"no-cors"}).then(()=>"sent",e=>"blocked "+e)'
        sleep 1
        after=$(wc -l <"$LOGS/web-server.out")
        result INFO web-public-loopback-fetch-result "eval result $(value result web-public-loopback-fetch); server saw $((after - before)) new request lines"
        check web-close-public-session 0 30 termios web --session p close
    fi

    # A public page opened in a loopback session cannot navigate back to loopback.
    if soft web-goto-public 0 60 termios web goto https://example.com/; then
        run web-set-loopback 30 termios web eval 'location.href="http://127.0.0.1:8765/index.html";1'
        sleep 2
        run web-href-loopback 30 termios web eval location.href
        href=$(value result web-href-loopback)
        case $href in
            *127.0.0.1*) result FAIL web-public-to-loopback-blocked "the public page reached $href" ;;
            *) result PASS web-public-to-loopback-blocked "stayed on $href" ;;
        esac
    fi

    # Records what plain http to a public host gives (no verdict).
    run web-plain-http 60 termios web open --headless --session h http://example.com/
    result INFO web-plain-http-result "exit $rc: error $(value error web-plain-http), $(value message web-plain-http)"
    run web-close-http-session 30 termios web --session h close

    # Page messages, eval, element references and key presses on the loopback page.
    # A NaN status in a forged resource entry must not break the network log.
    check web-goto-loopback 0 60 termios web goto "$U"
    run web-forge-nan-resource 30 termios web eval 'webkit.messageHandlers.termiosWeb.postMessage({kind:"resource",type:"x",url:"x",status:NaN});1'
    run web-network-log 30 termios web network
    if grep -q 'output is not valid JSON' "$LOGS/web-network-log.out"; then
        result FAIL web-network-json-with-nan "network printed {\"error\":\"output is not valid JSON\"} with exit $rc"
    else
        result PASS web-network-json-with-nan "exit $rc with a usable log"
    fi
    # A forged request entry that never finishes must not block wait --idle.
    run web-forge-request 30 termios web eval 'webkit.messageHandlers.termiosWeb.postMessage({kind:"request",id:"z",type:"fetch",method:"GET",url:"x"});1'
    run web-reload-after-forged-request 60 termios web reload
    run web-wait-idle 30 termios web wait --idle -T 3
    if [ $rc = 0 ]; then result PASS web-wait-idle-after-forged-request "wait --idle exit 0"
    else result FAIL web-wait-idle-after-forged-request "wait --idle exit $rc after a forged request entry"; fi
    # An expression that throws still runs exactly once.
    run web-eval-throws 30 termios web eval '(window.n=(window.n||0)+1, JSON.parse("{"))'
    run web-eval-count 30 termios web eval 'window.n'
    n=$(value result web-eval-count)
    if [ "$n" = 1 ]; then result PASS web-eval-runs-once "the expression ran once"
    else result FAIL web-eval-runs-once "the expression ran $n times"; fi
    # An element reference from before a reload is refused as stale.
    run web-query-h1 30 termios web query h1
    run web-reload 60 termios web reload
    run web-query-name 30 termios web query '#name'
    run web-click-stale 30 termios web click @1
    if [ $rc != 0 ] && grep -q 'stale' "$LOGS/web-click-stale.out"; then result PASS web-click-stale-reference "click @1 after reload: $(value error web-click-stale)"
    else result FAIL web-click-stale-reference "click @1 after reload gave exit $rc, $(value error web-click-stale); wanted stale-reference"; show web-click-stale 2; fi
    # press Enter respects a keydown handler that cancels the event.
    run web-cancel-keydown 30 termios web eval 'var i=document.getElementById("name");i.addEventListener("keydown",e=>e.preventDefault());i.focus();1'
    run web-press-enter 30 termios web press Enter
    run web-submitted-count 30 termios web eval 'window.submitted||0'
    if grep -q '"submitted" *: *true' "$LOGS/web-press-enter.out" || [ "$(value result web-submitted-count)" != 0 ]; then
        result FAIL web-press-respects-cancelled-keydown "Enter submitted the form although keydown was cancelled (submitted $(value result web-submitted-count))"
    else
        result PASS web-press-respects-cancelled-keydown "form not submitted"
    fi

    # close --all succeeds after the default session is already closed.
    run web-open-session-a 60 termios web open --headless --session a "$U"
    run web-close-default 30 termios web close
    run web-close-all 30 termios web close --all
    if [ $rc = 0 ]; then result PASS web-close-all "exit 0"
    else result FAIL web-close-all "close --all exit $rc, $(value error web-close-all)"; fi
    run web-sessions 30 termios web sessions
    result INFO web-sessions-left "$(grep '^{' "$LOGS/web-sessions.out" | tail -n 1)"
    run web-close-session-a 30 termios web --session a close
    run web-close-session-p 30 termios web --session p close

    # web open with a visible sheet is refused (exit 6) while a dialog is up.
    timeout 40 termios dialog confirm -T 30 one </dev/null >"$LOGS/web-sheet-dialog.out" 2>&1 &
    dialog=$!
    sleep 3
    run web-open-during-dialog 60 termios web open --session s "$U"
    sleep 2
    shot sheet-over-dialog 2
    if [ $rc = 6 ]; then result PASS web-open-refused-during-dialog "web open exit 6 while the dialog is up"
    else result FAIL web-open-refused-during-dialog "web open exit $rc while a dialog was up; wanted 6"; fi
    start=$(now)
    run web-close-session-s 30 termios web --session s close
    wait $dialog
    drc=$?
    result INFO dialog-after-sheet-close "dialog exit $drc, $(awk -v a="$start" -v b="$(now)" 'BEGIN { printf "%.0f", b - a }')s after the sheet was closed"

    # A dialog is shown and times out normally while a headless session exists.
    check web-open-headless-for-alert 0 60 termios web open --headless "$U"
    timeout 20 termios dialog confirm -T 5 visible </dev/null >"$LOGS/alert-with-headless.out" 2>&1 &
    dialog=$!
    sleep 2
    shot alert-with-headless-session 2
    wait $dialog
    rc=$?
    if [ $rc = 4 ]; then result PASS alert-shown-with-headless-session "alert shown and timed out (4); see the screenshot"
    else result FAIL alert-shown-with-headless-session "dialog exit $rc with a headless session open"; show alert-with-headless 3; fi

    # A full-page snapshot of a 20,000 px page is capped at 16,384 px and leaves
    # the view as it was: not page-tall afterwards (innerHeight well under
    # 5,000). innerHeight itself moves by a few pixels when the page grows,
    # with or without a snapshot, so it is measured after the growth and only
    # reported.
    run web-make-tall 30 termios web eval 'document.body.style.height="20000px";1'
    run web-height-before 30 termios web eval innerHeight
    run web-full-page-snapshot 90 termios web snapshot --full-page "$RW/tall.png"
    snaprc=$rc snaptime=$elapsed
    dims=$(python3 -c 'import struct, sys; d = open(sys.argv[1], "rb").read(24); print("%dx%d" % struct.unpack(">II", d[16:24]))' "$RW/tall.png" 2>&1)
    run web-height-after 30 termios web eval innerHeight
    hb=$(value result web-height-before) ha=$(value result web-height-after)
    h=${dims#*x}
    if [ $snaprc = 0 ] && [ "${h:-0}" -le 16384 ] && [ "${ha:-99999}" -lt 5000 ] 2>/dev/null; then
        result PASS web-full-page-snapshot-bounded "exit 0 in ${snaptime}s, $dims px, view kept its size (innerHeight $hb before, $ha after)"
    else
        result FAIL web-full-page-snapshot-bounded "exit $snaprc, snapshot $dims px in ${snaptime}s; innerHeight $hb before, $ha after"
        show web-full-page-snapshot 3
    fi

    # A C1 control character in a page title is escaped in the JSON output.
    run web-set-c1-title 30 termios web eval 'document.title="a\u009b2Jb";1'
    run web-read-c1-title 30 termios web eval document.title
    if od -An -tx1 "$LOGS/web-read-c1-title.out" | tr -d ' \n' | grep -q c29b; then
        result FAIL web-c1-title-escaped "U+009B reaches stdout unescaped (C2 9B); see the screenshot after printing it to the terminal"
        termios web eval document.title >/dev/tty 2>&1
        shot c1-title-on-terminal 2
    else
        result PASS web-c1-title-escaped "U+009B is escaped in the JSON output"
    fi
    run web-close-after-title 30 termios web close

    # Secrets in the Keychain: set, list, get and delete are recorded; more than 64 KiB is refused.
    run secret-set 30 sh -c 'echo v | termios secret set t1'
    result INFO secret-set-result "exit $rc: $(head -c 200 "$LOGS/secret-set.out" | tr '\n' ' ')"
    run secret-list 30 termios secret list
    result INFO secret-list-result "exit $rc: $(head -c 200 "$LOGS/secret-list.out" | tr '\n' ' ')"
    run secret-get 30 termios secret get t1
    result INFO secret-get-result "exit $rc: $(head -c 200 "$LOGS/secret-get.out" | tr '\n' ' ')"
    run secret-delete 30 termios secret delete t1
    result INFO secret-delete-result "exit $rc"
    timeout 20 sh -c 'head -c 70000 /dev/zero | termios secret set big' </dev/null >"$LOGS/secret-too-big.out" 2>&1 &
    big=$!
    sleep 3
    shot secret-too-big 1
    wait $big
    rc=$?
    if [ $rc = 2 ]; then result PASS secret-too-big-refused "exit 2: $(head -n 1 "$LOGS/secret-too-big.out")"
    else result FAIL secret-too-big-refused "70,000 bytes on stdin gave exit $rc; wanted 2 (at most 64 KiB)"; show secret-too-big 3; fi

    # Background downloads: a small file arrives intact; a large one is started and forgotten.
    check download-small 0 120 termios download -o "$RW/d.html" "$U"
    expect download-small-size download-small '"(bytes|size)"' "summary has the size"
    if cmp -s "$RW/d.html" "$RW/index.html"; then result PASS download-small-content "d.html matches the served page"
    else result FAIL download-small-content "d.html missing or different"; fi
    iso=$(wget -q -O - https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/ 2>/dev/null |
        grep -o 'alpine-standard-[0-9.]*-aarch64\.iso' | head -n 1)
    if [ -n "$iso" ]; then
        run download-large 60 termios download -T 2 -o "$RW/large.iso" "https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/$iso"
        id=$(value id download-large)
        run download-forget 30 termios download --forget "$id"
        result INFO download-forget "large download id '$id' (exit $rc); the workflow lists Library/Application Support/TermiosDownloads afterwards"
        run download-list 30 termios download --list
        result INFO download-list "$(head -c 300 "$LOGS/download-list.out" | tr '\n' ' ')"
    else
        result SKIP download-large "no large file found on the mirror"
    fi

    # The install confirmation for an app whose display name imitates another app (judged from the screenshot).
    mkdir -p "$RW/ipa/Payload/A.app"
    printf '<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>CFBundleIdentifier</key><string>com.example.a</string><key>CFBundleDisplayName</key><string>Calculator\ncom.apple.calculator\nVersion 9\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n</string></dict></plist>' \
        >"$RW/ipa/Payload/A.app/Info.plist"
    (cd "$RW/ipa" && python3 -m zipfile -c ../a.ipa Payload)
    timeout 20 termios install-ipa --via livecontainer "$RW/a.ipa" </dev/null >"$LOGS/install-forged-name.out" 2>&1 &
    install=$!
    sleep 4
    shot install-confirmation 2
    wait $install
    rc=$?
    result INFO install-confirmation-forged-name "exit $rc (cancelled by timeout if the confirmation waited); judge the confirmation from the screenshot: $(head -c 200 "$LOGS/install-forged-name.out" | tr '\n' ' ')"

    # termios listen in the foreground does not end the app; if it does, the
    # output stops after the "starting" line.
    echo "starting listen-in-foreground: termios listen -d 2"
    run listen-in-foreground 30 termios listen -d 2
    result INFO listen-in-foreground "the app survived termios listen -d 2, exit $rc: $(head -c 200 "$LOGS/listen-in-foreground.out" | tr '\n' ' ')"

    kill "$SERVER" 2>/dev/null
    SERVER=
fi

# ---------------------------------------------------------------------------
stage termux "toast in front, and the Termux:API additions, off by default"

# termios toast in front: a banner inside the app, no iOS dialog; usage
# errors are refused. Nothing before this leaves an iOS permission alert
# open (the notification checks come at the end), so the app is in front.
check toast 0 20 termios toast -g top -b '#303030' -c white "Termios self-test: a toast"
shot toast 1
check toast-usage 2 20 termios toast -g sideways hello
check toast-empty 2 20 termios toast "  "

# The permissions of the Termux:API gaps are off by default: a valid request
# is refused at once with status 5, before any iOS dialog.
check capture-permission-off 0 20 sh -c "termios permissions | tr -d ' \\n\\t' | grep -q '\"camera.capture\":{[^}]*\"level\":\"off\"'"
check capture-denied 5 20 termios camera --capture "$WORK/photo.jpg"
expect capture-denied-says capture-denied 'camera\.capture' "the refusal names the permission"
check contacts-list-permission-off 0 20 sh -c "termios permissions | tr -d ' \\n\\t' | grep -q '\"contacts.list\":{[^}]*\"level\":\"off\"'"
check contacts-all-denied 5 20 termios contacts --all
expect contacts-all-denied-says contacts-all-denied 'contacts\.list' "the refusal names the permission"
check sms-denied 5 20 termios sms -n 5550100 "Termios self-test"
check record-status 0 20 termios record --status
expect record-status-idle record-status '"recording" *: *false' "nothing records"
check sensor-steps 0 30 termios sensor --steps
expect sensor-steps-says sensor-steps '"steps_available"' "says whether steps are counted"

# ---------------------------------------------------------------------------
stage jit "termios jit-exec is registered and off until the user turns it on"

# A valid request with no files: the jit capability is off by default, so it
# is refused (exit 5) before any web view starts, and no response is written.
check jit-help 0 20 termios jit-exec -h
check jit-usage 2 20 termios jit-exec
jit_header='{"protocol":1,"kind":"request","tool":"tsc","args":[],"cwd":"/tmp","env":{},"options":{"tool_dir":"/tmp"},"files":[],"roots":[]}'
printf "TLP1\\$(printf '%03o' ${#jit_header})\\000\\000\\000%s" "$jit_header" >"$WORK/jit.req"
check jit-off 5 20 termios jit-exec "$WORK/jit.req" "$WORK/jit.resp"
expect jit-off-denied jit-off 'denied by policy \(jit' "the denial names the jit capability"
assert jit-off-no-response "no response file" test ! -e "$WORK/jit.resp"

# ---------------------------------------------------------------------------
stage dev "developer mode is off in a self-test launch and termios dev changes nothing"

check dev-help 0 20 termios dev -h
check dev-status-off 0 20 termios dev status
expect dev-status-says-off dev-status-off '^developer mode: off$' "termios dev status says off"
check dev-reset-off 1 20 termios dev reset --all
check dev-frontend-off 1 20 termios dev frontend init
assert dev-frontend-no-folder "termios dev frontend init made no folder" test ! -e /usr/local/share/termios/terminal
check dev-direct-off 1 20 termios-dev reset termios

# ---------------------------------------------------------------------------
stage listen "servers listen on this phone only while net.listen is off (the default)"

check listen-permission-off 0 20 sh -c "termios permissions | tr -d ' \\n\\t' | grep -q '\"net.listen\":{[^}]*\"level\":\"off\"'"
# termios serve -a is refused before it listens, with the way to turn it on.
check listen-serve-all 5 20 termios serve -a -p 18473 "$WWW"
expect listen-serve-all-says listen-serve-all 'net\.listen' "the refusal names the permission"
if command -v python3 >/dev/null 2>&1; then
    # A wildcard bind ends up on 127.0.0.1 (getsockname says so) and answers
    # there; a bind to an address that is not loopback fails with EACCES
    # (13); with the permission on, 192.0.2.1 would fail with EADDRNOTAVAIL.
    run listen-python 30 python3 -c '
import errno, socket
s = socket.socket()
s.bind(("0.0.0.0", 0))
s.listen(4)
host, port = s.getsockname()
print("wildcard bound to", host, port)
c = socket.create_connection(("127.0.0.1", port), timeout=5)
print("loopback connect ok")
c.close()
v6 = socket.socket(socket.AF_INET6)
v6.bind(("::", 0))
v6.listen(4)
print("dual-stack bound to", v6.getsockname()[0])
c = socket.create_connection(("127.0.0.1", v6.getsockname()[1]), timeout=5)
print("dual-stack loopback connect ok")
c.close()
try:
    socket.socket().bind(("192.0.2.1", 0))
    print("specific bind errno 0")
except OSError as e:
    print("specific bind errno", e.errno)
try:
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.connect(("192.0.2.1", 9))
    lan = probe.getsockname()[0]
except OSError:
    lan = None
if lan and not lan.startswith("127."):
    try:
        socket.socket().bind((lan, 0))
        print("lan bind errno 0")
    except OSError as e:
        print("lan bind errno", e.errno)
    try:
        socket.create_connection((lan, port), timeout=3).close()
        print("lan connect reached the server")
    except OSError as e:
        print("lan connect refused", e.errno)
else:
    print("no network address")
'
    show listen-python 20
    expect listen-wildcard-on-loopback listen-python '^wildcard bound to 127\.0\.0\.1 ' "getsockname reports 127.0.0.1"
    expect listen-wildcard-answers listen-python '^loopback connect ok$' "reachable on 127.0.0.1"
    expect listen-dual-stack listen-python '^dual-stack loopback connect ok$' ":: answers on 127.0.0.1"
    expect listen-specific-refused listen-python '^specific bind errno 13$' "bind to 192.0.2.1 fails with EACCES"
    if grep -q '^lan bind' "$LOGS/listen-python.out"; then
        expect listen-lan-bind-refused listen-python '^lan bind errno 13$' "bind to the network address fails with EACCES"
        expect listen-lan-unreachable listen-python '^lan connect refused' "the server is not reachable at the network address"
    else
        result SKIP listen-lan "no network address"
    fi
else
    # BusyBox httpd: a wildcard port answers on 127.0.0.1; an address that
    # is not loopback cannot be bound.
    busybox httpd -f -p 18474 -h "$WWW" >"$LOGS/listen-httpd.out" 2>&1 &
    httpd=$!
    sleep 2
    check listen-wildcard-answers 0 20 wget -q -O /dev/null http://127.0.0.1:18474/
    kill "$httpd" 2>/dev/null
    check listen-specific-refused 1 20 busybox httpd -f -p 192.0.2.1:18475 -h "$WWW"
    expect listen-specific-eacces listen-specific-refused 'Permission denied' "bind fails with EACCES"
fi
check listen-dmesg 0 20 sh -c 'dmesg | grep -q "NETPOLICY .*net.listen"'

# ---------------------------------------------------------------------------
stage jobs "the job spool: termios job, jobd and service from the overlay, and Queue Job"

for tool in termios-job termios-jobd termios-service; do
    assert "$tool-installed" "/usr/local/bin/$tool from the overlay" test -x "/usr/local/bin/$tool"
done
check service-help 0 30 termios service -h
JOBS_HOME=$WORK/jobs-home
# A spool of its own, so the user's spool and services are left alone.
export TERMIOS_SPOOL=$JOBS_HOME/spool TERMIOS_JOBS_CONF=$JOBS_HOME/jobs.conf TERMIOS_SERVICE_DIR=$JOBS_HOME/services
mkdir -p "$JOBS_HOME" && chmod 700 "$JOBS_HOME"
printf 'pointer_file =\n' >"$TERMIOS_JOBS_CONF"
# The number of termios jobd processes on this spool.
jobd_count() {
    for _p in /proc/[0-9]*; do
        tr '\000' ' ' <"$_p/cmdline" 2>/dev/null | grep -q "termios-jobd --spool $TERMIOS_SPOOL" && echo "${_p#/proc/}"
    done | wc -l | tr -d ' '
}
if command -v python3 >/dev/null 2>&1; then
    check job-version 0 120 termios job --version
    check service-add-jobd 0 60 termios service add jobd -- /usr/local/bin/termios-jobd --spool "$TERMIOS_SPOOL"
    # Two starts close together leave one daemon.
    run service-start-twice 300 sh -c 'termios service start jobd & termios service start jobd & wait'
    _deadline=$(( $(date +%s) + 120 ))
    while [ ! -s "$TERMIOS_SPOOL/jobd.json" ] && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    sleep 10
    _n=$(jobd_count)
    if [ "$_n" = 1 ]; then result PASS jobd-started-once "one daemon after two starts"
    else result FAIL jobd-started-once "$_n daemons after two starts"; show service-start-twice; fi
    run guest-job-add 120 termios job add --label selftest -- sh -c 'echo ran from the guest'
    _id=$(tail -n 1 "$LOGS/guest-job-add.out")
    check guest-job-runs 0 300 termios job wait "$_id" --timeout 240
    # Queue Job, through the app's self-test mode (app/SelfTest.m): a request
    # file names the template; the app writes the job as the action does and
    # answers in NAME.result. "checked" goes through the permission, which is
    # off; "unchecked" writes the job below that check.
    check job-template-add 0 120 termios job template add selftest-app -- sh -c 'echo "app job: $(cat)"'
    mkdir -p "$D/jobs"
    # The action writes to the spool the daemon announces in ~/.termios/jobd.json
    # (the default pointer_file): a second daemon for this part, on a spool
    # other than the default one, which the action must also use while that
    # daemon is stopped.
    check service-stop-jobd 0 120 termios service stop jobd
    TERMIOS_SPOOL=$HOME/.termios/selftest-spool
    TERMIOS_JOBS_CONF=$JOBS_HOME/default.conf
    : >"$TERMIOS_JOBS_CONF"
    check service-add-jobd-default 0 60 termios service add jobd-selftest -- /usr/local/bin/termios-jobd --spool "$TERMIOS_SPOOL"
    check service-start-default 0 300 termios service start jobd-selftest
    _deadline=$(( $(date +%s) + 120 ))
    while [ ! -s "$TERMIOS_SPOOL/jobd.json" ] && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    # Ready for the app once the pointer it reads names this spool and a live
    # termios-jobd (the app's own check in app/ShortcutsRun.m). The daemon
    # writes the pointer just after the spool's jobd.json.
    jobd_ready() {
        python3 -I -c 'import json, sys
p = json.load(open(sys.argv[1]))
c = open("/proc/%d/cmdline" % int(p["pid"]), "rb").read()
sys.exit(0 if p.get("spool") == sys.argv[2] and b"termios-jobd" in c else 1)' \
            "$HOME/.termios/jobd.json" "$TERMIOS_SPOOL" 2>/dev/null
    }
    _deadline=$(( $(date +%s) + 10 ))
    until jobd_ready || [ "$(date +%s)" -ge "$_deadline" ]; do sleep 1; done
    if jobd_ready; then _state=running; result PASS jobd-ready "the pointer names a live daemon on this spool"
    else _state=waiting; result FAIL jobd-ready "no pointer to a live daemon on $TERMIOS_SPOOL within 10 s"; fi
    # ask NAME MODE TEMPLATE: one request, written under a hidden name first.
    ask() { printf '%s %s\n' "$2" "$3" >"$D/jobs/.$1" && mv "$D/jobs/.$1" "$D/jobs/$1"; }
    ask app-denied checked selftest-app
    ask app-ok unchecked selftest-app
    ask app-missing unchecked no-such-template
    _deadline=$(( $(date +%s) + 60 ))
    while { [ ! -e "$D/jobs/app-denied.result" ] || [ ! -e "$D/jobs/app-ok.result" ] ||
            [ ! -e "$D/jobs/app-missing.result" ]; } && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    for _r in app-denied app-ok app-missing; do
        cp "$D/jobs/$_r.result" "$LOGS/$_r.out" 2>/dev/null || echo "no answer from the app" >"$LOGS/$_r.out"
    done
    expect queue-job-refused-while-off app-denied '^error .*Allow Shortcuts to queue jobs' "refused, naming the setting"
    expect queue-job-written app-ok "^queued app-[0-9]{8}T[0-9]{6}Z-[0-9a-f]{8} $_state\$" "queued with the contract's ID"
    _id=$(sed -n 's/^queued \([^ ]*\) .*/\1/p' "$D/jobs/app-ok.result" 2>/dev/null)
    if [ -n "$_id" ]; then
        check app-job-runs 0 300 termios job wait "$_id" --timeout 240
        check app-job-status 0 60 termios job status "$_id" --json
        expect app-job-from-app app-job-status '"source": "app"' "marked as coming from the app"
    else
        result FAIL app-job-runs "no job ID from the app"
    fi
    _id=$(sed -n 's/^queued \([^ ]*\) .*/\1/p' "$D/jobs/app-missing.result" 2>/dev/null)
    if [ -n "$_id" ]; then
        check app-job-undefined-template 1 300 termios job wait "$_id" --timeout 240
        check app-job-refused-status 0 60 termios job status "$_id" --json
        expect app-job-refused app-job-refused-status '"state": "rejected"' "refused by the daemon"
    else
        result FAIL app-job-undefined-template "no job ID from the app"
    fi
    # With the daemon stopped the action says the job waits, and the job runs
    # once the daemon starts.
    check service-stop-default 0 120 termios service stop jobd-selftest
    _deadline=$(( $(date +%s) + 30 ))
    while jobd_ready && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    ask app-waiting unchecked selftest-app
    _deadline=$(( $(date +%s) + 60 ))
    while [ ! -e "$D/jobs/app-waiting.result" ] && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    cp "$D/jobs/app-waiting.result" "$LOGS/app-waiting.out" 2>/dev/null || echo "no answer from the app" >"$LOGS/app-waiting.out"
    expect queue-job-waiting app-waiting '^queued app-[0-9]{8}T[0-9]{6}Z-[0-9a-f]{8} waiting$' "waiting while the daemon is stopped"
    _id=$(sed -n 's/^queued \([^ ]*\) .*/\1/p' "$D/jobs/app-waiting.result" 2>/dev/null)
    check service-restart-default 0 300 termios service start jobd-selftest
    if [ -n "$_id" ]; then
        check app-job-runs-after-start 0 300 termios job wait "$_id" --timeout 240
    else
        result FAIL app-job-runs-after-start "no job ID from the app"
    fi
    termios service stop jobd-selftest >/dev/null 2>&1
else
    result SKIP job-spool "needs python3 from the network stage"
fi
unset TERMIOS_SPOOL TERMIOS_JOBS_CONF TERMIOS_SERVICE_DIR

# ---------------------------------------------------------------------------
stage sessions "termios sessions: sessions, a kept program and a queued job, and a source that hangs"

# A kept program and a spool of the test's own, so the user's are left alone.
# Real tmux when the network stage could install it, else a stand-in that
# keeps its sessions as files.
export TERMIOS_KEEP_DIR=$WORK/sessions-keep TERMIOS_KEEP_SOCKET=termios-selftest TERMIOS_SPOOL=$WORK/sessions-spool
if ! command -v tmux >/dev/null 2>&1 && [ "$NET" = 1 ]; then
    soft apk-add-tmux 0 300 apk add tmux
fi
if ! command -v tmux >/dev/null 2>&1; then
    mkdir -p "$WORK/sessions-tmux/s"
    cat >"$WORK/sessions-tmux/tmux" <<'SH'
#!/bin/sh
d=${0%/*}/s
[ "$1" = -L ] && shift 2
case $1 in
    new-session) while [ $# -gt 0 ]; do [ "$1" = -s ] && : >"$d/$2"; shift; done ;;
    has-session) [ -e "$d/${3#=}" ] ;;
    kill-session) rm -f "$d/${3#=}" ;;
    list-sessions) for f in "$d"/*; do [ -e "$f" ] && echo "${f##*/} 0 $(date +%s)"; done ;;
esac
exit 0
SH
    chmod +x "$WORK/sessions-tmux/tmux"
    export TERMIOS_KEEP_TMUX=$WORK/sessions-tmux/tmux
    result INFO sessions-tmux "no tmux; a stand-in records the kept program"
fi
check sessions-keep-start 0 60 termios keep selftest-kept -- sleep 600
check sessions-keep-waiting 0 30 termios keep waiting selftest-kept "self-test question"
_job=
if command -v python3 >/dev/null 2>&1; then
    check sessions-job-add 0 120 termios job add --label sessions-selftest -- true
    _job=$(tail -n 1 "$LOGS/sessions-job-add.out")
fi
check sessions-json 0 120 termios sessions --json --timeout 90
result INFO sessions-json-time "${elapsed}s"
if json_ok "$LOGS/sessions-json.out"; then result PASS sessions-json-valid "one JSON object"
else result FAIL sessions-json-valid "not valid JSON"; show sessions-json; fi
expect sessions-json-format sessions-json '"format":"termios-sessions/1"'
expect sessions-json-session sessions-json '"sessions":\[\{' "the test's own terminal session is listed"
expect sessions-json-kept sessions-json '"name":"selftest-kept","readable":true,"state":"alive"' "the kept program, running"
expect sessions-json-waiting sessions-json '"name":"selftest-kept"[^}]*"waiting":true[^}]*"waiting_text":"self-test question"' \
    "marked as waiting for you, with its question"
if [ -n "$_job" ]; then
    expect sessions-json-job sessions-json "\"id\":\"$_job\"" "the queued job"
    expect sessions-json-job-label sessions-json '"label":"sessions-selftest"' "with its label"
else
    result SKIP sessions-json-job "needs python3 from the network stage"
fi
check sessions-table 0 120 termios sessions --timeout 90
expect sessions-table-kept sessions-table '^  selftest-kept +alive' "the table lists the kept program"
expect sessions-table-waiting sessions-table '^ +waiting for you: self-test question$' "and its question"
# termios keep that never answers: the listing still comes, within the limit.
mkdir -p "$WORK/sessions-hang"
printf '#!/bin/sh\necho $$ >"%s"\nexec sleep 600\n' "$WORK/sessions-hang/pid" >"$WORK/sessions-hang/termios-keep"
chmod +x "$WORK/sessions-hang/termios-keep"
run sessions-hang 120 env PATH="$WORK/sessions-hang:$PATH" termios sessions --json --timeout 5
if [ "$rc" = 0 ] && awk -v e="$elapsed" 'BEGIN { exit !(e < 5 + 25) }'; then
    result PASS sessions-hang-bounded "exit 0 in ${elapsed}s with --timeout 5"
else
    result FAIL sessions-hang-bounded "exit $rc in ${elapsed}s with --timeout 5"; show sessions-hang
fi
if json_ok "$LOGS/sessions-hang.out"; then result PASS sessions-hang-valid "still one JSON object"
else result FAIL sessions-hang-valid "not valid JSON"; show sessions-hang; fi
expect sessions-hang-reported sessions-hang '"keep":\{"detail":"termios-keep did not answer in time","state":"timeout"\}' \
    "the stuck source is reported as timed out"
kill "$(cat "$WORK/sessions-hang/pid" 2>/dev/null)" 2>/dev/null
termios keep stop selftest-kept >/dev/null 2>&1
[ -n "${TERMIOS_KEEP_TMUX:-}" ] || tmux -L termios-selftest kill-server >/dev/null 2>&1
unset TERMIOS_KEEP_DIR TERMIOS_KEEP_SOCKET TERMIOS_SPOOL TERMIOS_KEEP_TMUX

# ---------------------------------------------------------------------------
stage app-extras "the Inbox hook, Home Screen quick actions and font import, through the app"

# app_ask NAME: one request to the app's side (app/SelfTest.m), answered in
# $D/app/NAME.result within SECONDS (default 30). Copies the answer to the
# check's log.
app_ask() {
    mkdir -p "$D/app"
    rm -f "$D/app/$1.result"
    : >"$D/app/.$1" && mv "$D/app/.$1" "$D/app/$1"
    _deadline=$(( $(date +%s) + ${2:-30} ))
    while [ ! -e "$D/app/$1.result" ] && [ "$(date +%s)" -lt "$_deadline" ]; do sleep 1; done
    cp "$D/app/$1.result" "$LOGS/$1.out" 2>/dev/null || echo "no answer from the app" >"$LOGS/$1.out"
}
# wait_for SECONDS COMMAND...: until COMMAND succeeds or the time is up.
wait_for() {
    _deadline=$(( $(date +%s) + $1 ))
    shift
    until "$@" || [ "$(date +%s)" -ge "$_deadline" ]; do sleep 1; done
    "$@"
}

_hook=/root/bin/termios-inbox-hook
_calls=$WORK/inbox-hook.calls
[ -e "$_hook" ] && mv "$_hook" "$WORK/saved-inbox-hook"
mkdir -p /root/bin
cat >"$_hook" <<HOOK
#!/bin/sh
printf '%s:%s\n' "\$#" "\$1" >>"$_calls"
echo "hook ran for \$1"
HOOK
chmod 755 "$_hook"
rm -f "$_calls" /root/Inbox/selftest-inbox-hook-*

app_ask inbox-hook-off
expect inbox-hook-off-imported inbox-hook-off '^importing selftest-inbox-hook-off.txt hook off$' "the app imports with the hook off"
if wait_for 30 test -e /root/Inbox/selftest-inbox-hook-off.txt; then
    sleep 3
    assert inbox-hook-off-runs-nothing "the file landed and no hook ran" test ! -e "$_calls"
else
    result FAIL inbox-hook-off-runs-nothing "the file did not land in /root/Inbox within 30 s"
fi

app_ask inbox-hook-on
expect inbox-hook-on-imported inbox-hook-on '^importing selftest-inbox-hook-on.txt hook on$' "the app imports with the hook on"
if wait_for 30 test -s "$_calls"; then
    sleep 2
    cp "$_calls" "$LOGS/inbox-hook-calls.out"
    expect inbox-hook-on-argument inbox-hook-calls '^1:/root/Inbox/selftest-inbox-hook-on\.txt$' \
        "one argument, the guest path"
    assert inbox-hook-on-once "the hook ran once" test "$(wc -l <"$_calls" | tr -d ' ')" = 1
    run inbox-hook-event 30 sh -c 'sleep 1; grep " inbox-hook termios-inbox-hook /root/Inbox/selftest-inbox-hook-on.txt: exit 0" /run/termios/events.log'
    if [ $rc = 0 ]; then result PASS inbox-hook-event "events.log has the run"
    else result WARN inbox-hook-event "no inbox-hook line in /run/termios/events.log"; fi
else
    result FAIL inbox-hook-on-argument "the hook did not run within 30 s"
fi
rm -f "$_hook" /root/Inbox/selftest-inbox-hook-*
[ -e "$WORK/saved-inbox-hook" ] && mv "$WORK/saved-inbox-hook" "$_hook"

app_ask quick-actions
expect quick-action-new-session quick-actions 'app\.termios\.quick-action\.new-session' "New Session is set"
expect quick-action-sessions quick-actions 'app\.termios\.quick-action\.sessions' "Sessions is set"

app_ask font-broken
expect font-broken-refused font-broken '^refused deleted unlisted: ' "refused, deleted and not listed"

# ---------------------------------------------------------------------------
stage notify "notifications, after every check that needs the app in front"

# The workflow asks simctl to grant the notification permission, which not
# every Xcode can do. Without it, the first termios notify shows iOS's
# permission alert, which nothing here can answer and which keeps the app
# out of the foreground from then on: so this stage comes after every check
# that needs the app in front, and its checks are WARN. With the permission
# granted they are real checks.
if termios keepalive status --json 2>/dev/null | tr -d ' \n\t' | grep -q '"notifications":"authorized"'; then
    notify_granted=1
    result INFO notify-permission "granted before the stage: the notify checks must pass"
else
    notify_granted=
    result INFO notify-permission "not granted: termios notify shows iOS's alert, and the notify checks are WARN"
fi
# notify_soft NAME DETAIL: FAIL with the permission granted, else WARN.
notify_soft() {
    if [ -n "$notify_granted" ]; then result FAIL "$1" "$2"; else result WARN "$1" "$2"; fi
}

shot terminal-before-notify 3
timeout 25 termios notify -t "Termios self-test" "hello from the guest" </dev/null >"$LOGS/notify.out" 2>&1 &
notify=$!
sleep 2
shot notify 2
wait $notify
rc=$?
case $rc in
    0) result PASS notify "scheduled" ;;
    1) notify_soft notify "exit 1: not allowed" ;;
    143|124) notify_soft notify "still waiting after 25 s (permission alert unanswered), cancelled" ;;
    *) result FAIL notify "exit $rc" ;;
esac
show notify
shot after-notify 1

# termios notify --image and --tap: their arguments are read before anything
# is posted (a refused image is exit 2). Each call counts against the notify
# rate (5 at once).
printf 'GIF89a\001\000\001\000\000\000\000;' >"$WORK/dot.gif"
check notify-tap-usage 2 20 termios notify --tap hello
check notify-image-missing 2 20 termios notify --image "$WORK/no-such.png" hello
timeout 25 termios notify -t "Termios self-test" --image "$WORK/dot.gif" "an image" </dev/null >"$LOGS/notify-image.out" 2>&1
rc=$?
case $rc in
    0) result PASS notify-image "scheduled with the image" ;;
    1) notify_soft notify-image "exit 1: not allowed or the attachment was refused" ; show notify-image ;;
    143|124) notify_soft notify-image "the image was taken; still waiting after 25 s (permission alert unanswered), cancelled" ;;
    *) result FAIL notify-image "exit $rc"; show notify-image ;;
esac

# A question nobody answers (what phone_ask of termios mcp runs): no answer
# in 3 s is exit 4 with nothing on stdout. Exit 5 is the notification rate
# (5 at once), which the checks above may have used up.
timeout 40 termios notify -t "Termios self-test" --ask "unanswered question" --option Yes --option No \
    --wait 3 --json </dev/null >"$LOGS/notify-ask.out" 2>"$LOGS/notify-ask.err"
rc=$?
cat "$LOGS/notify-ask.err" >>"$LOGS/notify-ask.out"
case $rc in
    4)
        if grep -q '^{' "$LOGS/notify-ask.out"; then result FAIL notify-ask-no-answer "exit 4 but an answer was printed"
        else result PASS notify-ask-no-answer "no answer in 3 s: exit 4"; fi
        expect notify-ask-no-answer-says notify-ask 'no answer within 3 s' "the timeout is reported on stderr" ;;
    5) result WARN notify-ask-no-answer "exit 5: refused (the notification rate)"; show notify-ask ;;
    1) notify_soft notify-ask-no-answer "exit 1: not allowed"; show notify-ask ;;
    143|124) notify_soft notify-ask-no-answer "still waiting after 40 s (permission alert unanswered), cancelled" ;;
    *) result FAIL notify-ask-no-answer "exit $rc"; show notify-ask ;;
esac

# Busy jobs ended with --notify: notifications under the notify permission
# and its rate (5 at once), like termios notify's. Six in a row, after the
# checks above: at least one is refused, and every job still ends.
: >"$LOGS/busy-notify.out"
_refused=0 _ended=0
for _i in 1 2 3 4 5 6; do
    _job=$(termios keepalive job begin -- "selftest-busy-notify" 2>>"$LOGS/busy-notify.out")
    if termios keepalive job end "$_job" --notify >>"$LOGS/busy-notify.out" 2>&1; then
        _ended=$((_ended + 1))
    fi
done
_refused=$(grep -c 'ended without a notification' "$LOGS/busy-notify.out")
if [ "$_ended" = 6 ] && [ "$_refused" -ge 1 ]; then
    result PASS busy-notify-limited "6 jobs ended; $_refused notifications refused by the notify rate"
else
    result FAIL busy-notify-limited "$_ended of 6 jobs ended, $_refused notifications refused (expected at least 1)"
    show busy-notify
fi
if termios keepalive job list 2>/dev/null | grep -q selftest-busy-notify; then
    result FAIL busy-notify-ended "a job is still listed after its end"
else
    result PASS busy-notify-ended "no job left"
fi

# ---------------------------------------------------------------------------
stage last "a check that ends the app if the argument limit does not hold"

# A command with 60,000 arguments is refused with exit 2. If the app ends
# here, the output stops after the "starting" line and the workflow collects
# the crash report.
echo "starting many-arguments-refused: termios haptic with 60,000 arguments"
run many-arguments 60 sh -c 'termios haptic $(yes x | head -n 60000)'
if [ $rc = 2 ]; then result PASS many-arguments-refused "exit 2"
else result FAIL many-arguments-refused "exit $rc; wanted 2"; show many-arguments 3; fi

# ---------------------------------------------------------------------------
echo
echo "SUMMARY pass=$pass fail=$fail warn=$warn skip=$skip"
[ $fail = 0 ]
