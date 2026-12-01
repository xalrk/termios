# termios-setup doctor: read-only checks with suggested fixes.
# Sourced by termios-setup; uses its ts_* helpers.

TS_DOC_FAILS=0
TS_DOC_WARNS=0
TS_DOC_HOST=${TERMIOS_SETUP_CHECK_HOST:-dl-cdn.alpinelinux.org}

doc_ok() { printf '[ ok ] %s\n' "$*"; }
doc_warn() { printf '[warn] %s\n' "$*"; TS_DOC_WARNS=$((TS_DOC_WARNS + 1)); }
doc_fail() { printf '[FAIL] %s\n' "$*"; TS_DOC_FAILS=$((TS_DOC_FAILS + 1)); }
doc_fix() { printf '       fix: %s\n' "$*"; }
doc_note() { printf '       %s\n' "$*"; }

# Print response headers of an HTTPS HEAD request.
doc_head() {
    if ts_have curl; then
        curl --proto '=https' --silent --show-error --head --max-time 20 "$1" 2>&1
    else
        wget -S --spider -T 20 "$1" 2>&1
    fi
}

doc_disk() {
    _free_kib=$(df -Pk / 2>/dev/null | awk 'NR == 2 { print $4 }')
    if [ -z "$_free_kib" ]; then
        _free_kib=$(stat -f -c '%a %S' / 2>/dev/null | awk '{ printf "%d", $1 * $2 / 1024 }')
    fi
    _source="guest filesystem"
    if [ -x /usr/local/bin/termios-info ]; then
        _bytes=$(/usr/local/bin/termios-info 2>/dev/null | sed -n 's/.*"disk_free"[[:space:]]*:[[:space:]]*\([0-9][0-9]*\).*/\1/p')
        if [ -n "$_bytes" ]; then
            _free_kib=$((_bytes / 1024))
            _source="device storage (termios-info)"
        fi
    fi
    if [ -z "$_free_kib" ]; then
        doc_warn "disk: cannot read free space"
        return
    fi
    _free_mib=$((_free_kib / 1024))
    if [ "$_free_mib" -lt 512 ]; then
        doc_fail "disk: ${_free_mib} MiB free on $_source"
        doc_fix "remove unused profiles' packages (apk del ...), clear caches (rm -rf ~/.cache ~/.npm/_cacache), or free space on the device"
    elif [ "$_free_mib" -lt 2048 ]; then
        doc_warn "disk: ${_free_mib} MiB free on $_source; compilers and JDKs need 0.3 to 1 GiB each"
    else
        doc_ok "disk: ${_free_mib} MiB free on $_source"
    fi
}

doc_dns() {
    _ns=$(awk '$1 == "nameserver" { printf "%s%s", sep, $2; sep = " " }' /etc/resolv.conf 2>/dev/null)
    if [ -z "$_ns" ]; then
        doc_fail "DNS: /etc/resolv.conf lists no nameserver"
        doc_fix "echo 'nameserver 1.1.1.1' > /etc/resolv.conf"
        return
    fi
    if ts_have getent && _addr=$(getent hosts "$TS_DOC_HOST" 2>/dev/null) && [ -n "$_addr" ]; then
        doc_ok "DNS: $TS_DOC_HOST resolves to $(printf '%s' "$_addr" | awk '{ print $1; exit }') (nameserver $_ns)"
    elif nslookup "$TS_DOC_HOST" >/dev/null 2>&1; then
        doc_ok "DNS: $TS_DOC_HOST resolves (nameserver $_ns)"
    else
        doc_fail "DNS: cannot resolve $TS_DOC_HOST with nameserver $_ns"
        doc_fix "check the network connection, or use another resolver: echo 'nameserver 9.9.9.9' > /etc/resolv.conf"
    fi
}

doc_https() {
    _bundle=/etc/ssl/certs/ca-certificates.crt
    if [ ! -s "$_bundle" ]; then
        doc_warn "HTTPS: $_bundle is missing"
        doc_fix "apk add ca-certificates"
    fi
    _hdrs=$(doc_head "https://$TS_DOC_HOST/alpine/")
    if printf '%s\n' "$_hdrs" | grep -qi '^ *HTTP/[0-9.]* [23]'; then
        doc_ok "HTTPS: https://$TS_DOC_HOST answers"
        TS_DOC_DATE=$(printf '%s\n' "$_hdrs" | sed -n 's/^ *[Dd]ate: *//p' | tr -d '\r' | head -n 1)
    else
        doc_fail "HTTPS: no answer from https://$TS_DOC_HOST"
        doc_note "$(printf '%s\n' "$_hdrs" | tail -n 1)"
        doc_fix "check DNS and the clock (certificates are rejected when the clock is wrong); apk add ca-certificates"
    fi
}

doc_clock() {
    _now=$(date -u +%s)
    _zone=UTC
    if [ -n "${TZ-}" ]; then
        _zone=$TZ
    elif [ -L /etc/localtime ]; then
        _zone=$(readlink /etc/localtime | sed 's|.*/zoneinfo/||')
    elif [ -f /etc/timezone ]; then
        _zone=$(cat /etc/timezone)
    fi
    if [ -z "${TS_DOC_DATE-}" ]; then
        doc_warn "clock: $(date '+%Y-%m-%d %H:%M %Z') ($_zone); no server time to compare with"
        return
    fi
    _server=$(date -u -D '%a, %d %b %Y %H:%M:%S' -d "${TS_DOC_DATE% GMT}" +%s 2>/dev/null ||
        date -u -d "$TS_DOC_DATE" +%s 2>/dev/null)
    if [ -z "$_server" ]; then
        doc_warn "clock: cannot parse the server date '$TS_DOC_DATE'"
        return
    fi
    _skew=$((_now - _server))
    [ "$_skew" -lt 0 ] && _skew=$((-_skew))
    if [ "$_skew" -gt 300 ]; then
        doc_fail "clock: differs from $TS_DOC_HOST by ${_skew} s"
        doc_fix "the guest uses the device clock; enable automatic date and time in iOS Settings > General > Date & Time"
    else
        doc_ok "clock: within ${_skew} s of $TS_DOC_HOST; time zone $_zone"
    fi
}

doc_repos() {
    _file=/etc/apk/repositories
    if [ ! -s "$_file" ]; then
        doc_fail "apk: $_file is empty"
        doc_fix "termios-setup base"
        return
    fi
    _release=$(cut -d. -f1,2 /etc/alpine-release 2>/dev/null)
    _arch=$(apk --print-arch 2>/dev/null || uname -m)
    _repos=$(grep -v '^[[:space:]]*#' "$_file" | grep -v '^[[:space:]]*$')
    _bad=0
    for _r in $_repos; do
        case $_r in
            @*) continue ;;
            http://*) doc_warn "apk: $_r uses plain HTTP"; doc_fix "termios-setup base (rewrites the list with HTTPS)" ;;
        esac
        case $_r in
            */v"$_release"/*) ;;
            */edge/*) doc_warn "apk: $_r is edge on a v$_release system; mixing them can break packages" ;;
            *) doc_warn "apk: $_r does not match the installed release v$_release" ;;
        esac
        if doc_head "$_r/$_arch/APKINDEX.tar.gz" | grep -qi '^ *HTTP/[0-9.]* 200'; then
            :
        else
            doc_fail "apk: index not reachable: $_r/$_arch/APKINDEX.tar.gz"
            _bad=1
        fi
    done
    printf '%s\n' "$_repos" | grep -q '/community$' ||
        doc_warn "apk: the community repository is not enabled; most developer tools are there"
    [ "$_bad" = 0 ] && doc_ok "apk: $(printf '%s\n' "$_repos" | wc -l | tr -d ' ') repositories reachable for v$_release ($_arch)"
    _newest=$(ls -t /var/cache/apk/APKINDEX.*.tar.gz 2>/dev/null | head -n 1)
    if [ -z "$_newest" ]; then
        doc_warn "apk: no package index downloaded yet"
        doc_fix "apk update"
    elif [ -z "$(find "$_newest" -mtime -7 2>/dev/null)" ]; then
        doc_warn "apk: package index is more than a week old"
        doc_fix "apk update && apk upgrade"
    fi
}

doc_path() {
    _missing=
    for _d in /usr/local/bin /usr/bin /bin /usr/sbin /sbin; do
        case ":$PATH:" in *":$_d:"*) ;; *) _missing="$_missing $_d" ;; esac
    done
    if [ -n "$_missing" ]; then
        doc_fail "PATH: missing$_missing"
        doc_fix "termios-setup base (sets PATH in ~/.profile), then start a new login shell"
    else
        doc_ok "PATH: $PATH"
    fi
    if [ -d "$HOME/.local/bin" ]; then
        case ":$PATH:" in
            *":$HOME/.local/bin:"*) ;;
            *) doc_warn "PATH: $HOME/.local/bin exists but is not on PATH" ;;
        esac
    fi
}

doc_terminal() {
    if [ -z "${TERM-}" ] || [ "$TERM" = dumb ]; then
        doc_warn "terminal: TERM is '${TERM-}'; full-screen programs need a terminal type"
        doc_fix "export TERM=xterm-256color (termios-setup base adds it to ~/.profile)"
    else
        _first=$(printf '%s' "$TERM" | cut -c1)
        _found=
        for _d in /etc/terminfo /usr/share/terminfo /lib/terminfo; do
            [ -e "$_d/$_first/$TERM" ] && _found=$_d
        done
        if [ -n "$_found" ]; then
            doc_ok "terminal: TERM=$TERM (terminfo in $_found)${COLORTERM:+, COLORTERM=$COLORTERM}"
        else
            doc_warn "terminal: no terminfo entry for TERM=$TERM"
            doc_fix "apk add ncurses-terminfo-base"
        fi
    fi
    case "${LC_ALL:-${LC_CTYPE:-${LANG-}}}" in
        *UTF-8*|*utf8*|*UTF8*|*utf-8*) doc_ok "locale: ${LC_ALL:-${LC_CTYPE:-$LANG}}" ;;
        *) doc_warn "locale: LANG is '${LANG-}'; programs may print non-ASCII text incorrectly"
           doc_fix "export LANG=C.UTF-8 (termios-setup base adds it to ~/.profile)" ;;
    esac
    if [ -n "${NO_COLOR-}" ]; then
        doc_note "NO_COLOR=$NO_COLOR is set (the runtime adds it to every program it starts unless NO_COLOR is already in the environment); programs print without colour"
    fi
    if [ -t 1 ] && _size=$(stty size 2>/dev/null); then
        _cols=${_size#* }
        if [ "$_cols" -lt 40 ]; then
            doc_warn "terminal: $_cols columns; many tools assume 80 (use a smaller font or landscape)"
        else
            doc_ok "terminal: ${_size% *} rows x $_cols columns"
        fi
    fi
}

doc_memory() {
    _avail=$(awk '/^MemAvailable:/ { print int($2 / 1024) }' /proc/meminfo 2>/dev/null)
    [ -n "$_avail" ] && doc_ok "memory: about $_avail MiB available to the guest"
    if [ -x /usr/local/bin/termios-keepalive ]; then
        _ka=$(/usr/local/bin/termios-keepalive status 2>/dev/null | sed -n 's/^keep-alive: //p')
        doc_note "keep-alive: ${_ka:-unknown} (termios-keepalive on keeps long installs running in the background)"
    fi
}

ts_doctor() {
    doc_disk
    doc_dns
    doc_https
    doc_clock
    doc_repos
    doc_path
    doc_terminal
    doc_memory
    printf '\n%s failure(s), %s warning(s)\n' "$TS_DOC_FAILS" "$TS_DOC_WARNS"
    [ "$TS_DOC_FAILS" = 0 ]
}
