# termios session journal: shell integration for ash (BusyBox), bash and zsh.
#
# Source it at the end of the shell's start-up file:
#   ash:  ~/.profile sets ENV=~/.shrc, and ~/.shrc ends with
#           . /usr/local/share/termios/journal.sh
#   bash: ~/.bashrc ends with the same line
#   zsh:  ~/.zshrc ends with the same line
#
# Records each top-level command (start time, directory, exit status,
# duration) in the journal kept by termios-journal. Never records output.
# Commands typed with a leading space are recorded as "(private)", and
# arguments that look like secrets are replaced by "<redacted>".
#
# Settings (environment): TERMIOS_JOURNAL=off disables it;
# TERMIOS_JOURNAL_REDACT adds glob patterns of words to redact;
# TERMIOS_JOURNAL_PROJECTS=off stops per-project journals;
# TERMIOS_JOURNAL_ASH_TEXT=tail makes ash read the last line of its history
# file at each prompt (off by default: one more process per prompt).
#
# Copyright (C) 2026 the TermiOS contributors. GPLv3 with the additional
# terms in LICENSE.IOS; see LICENSE.md.
# shellcheck shell=sh disable=SC3043,SC3044,SC3045,SC3054,SC3028,SC2034,SC3060,SC3047,SC2154

case $- in
    *i*) ;;
    *) return 0 2>/dev/null ;;
esac
if [ "${TERMIOS_JOURNAL:-on}" = off ] || [ -n "${_tj_sid:-}" ]; then
    return 0 2>/dev/null
fi

if [ -n "${ZSH_VERSION:-}" ]; then
    _tj_shell=zsh
elif [ -n "${BASH_VERSION:-}" ]; then
    _tj_shell=bash
else
    _tj_shell=ash
fi
_tj_bin=${TERMIOS_JOURNAL_BIN:-termios-journal}
_tj_start_out=$("$_tj_bin" start --shell "$_tj_shell" --pid "$$") || {
    unset _tj_start_out
    return 0 2>/dev/null
}
eval "$_tj_start_out"
unset _tj_start_out
_tj_tab=$(printf '\t')
_tj_nl='
'
_tj_cr=$(printf '\r')
_tj_n=0
_tj_ppwd=
_tj_proj=

# Escape a field: backslash, tab, newline, carriage return. Sets _tj_e.
_tj_esc() {
    _tj_e=$1
    case $_tj_e in
        *[\\"$_tj_tab$_tj_nl$_tj_cr"]*)
            _tj_e=${_tj_e//\\/\\\\}
            _tj_e=${_tj_e//"$_tj_tab"/\\t}
            _tj_e=${_tj_e//"$_tj_nl"/\\n}
            _tj_e=${_tj_e//"$_tj_cr"/\\r}
            ;;
    esac
}

# Replace secret-looking words. Sets _tj_r. The case below is the fast
# path: most command lines match none of these and cost one comparison.
_tj_redact() {
    _tj_r=$1
    case $1 in
        " "*) _tj_r="(private)"; return 0 ;;
        *[Pp][Aa][Ss][Ss]*|*[Tt][Oo][Kk][Ee][Nn]*|*[Ss][Ee][Cc][Rr][Ee][Tt]*|*[Kk][Ee][Yy]*|*[Aa][Uu][Tt][Hh]*|\
        *[Cc][Rr][Ee][Dd]*|*[Bb][Ee][Aa][Rr][Ee][Rr]*|*gh[pousr]_*|*github_pat_*|*glpat-*|*xox[abprs]-*|\
        *sk-*|*AKIA*|*AIza*|*eyJ*|*BEGIN*|*://*:*@*) ;;
        *) [ -n "${TERMIOS_JOURNAL_REDACT:-}" ] || return 0 ;;
    esac
    _tj_out=
    _tj_prev=
    _tj_hit=
    _tj_rest=
    case $- in *f*) _tj_nog=1 ;; *) _tj_nog= ;; esac
    if [ "$_tj_shell" = zsh ]; then
        setopt local_options sh_word_split
    else
        set -f
    fi
    for _tj_w in $1; do
        _tj_new=$_tj_w
        if [ -n "$_tj_rest" ]; then
            _tj_new="<redacted>"
        else
            case $_tj_prev in
                --password|--passwd|--pass|--token|--secret|--api-key|--apikey|--access-token|--auth-token|\
                --client-secret|--private-key|[Bb]earer|[Bb]asic|[Tt]oken|*[Aa]uthorization:|-u|--user)
                    _tj_new="<redacted>" ;;
            esac
            case $_tj_w in
                *=*)
                    case ${_tj_w%%=*} in
                        *[Pp][Aa][Ss][Ss]*|*[Tt][Oo][Kk][Ee][Nn]*|*[Ss][Ee][Cc][Rr][Ee][Tt]*|*[Kk][Ee][Yy]*|\
                        *[Aa][Uu][Tt][Hh]*|*[Cc][Rr][Ee][Dd]*)
                            _tj_new="${_tj_w%%=*}=<redacted>" ;;
                    esac ;;
            esac
            case $_tj_w in
                *://*:*@*) _tj_new="${_tj_w%%://*}://<redacted>@${_tj_w#*@}" ;;
                gh[pousr]_*|[\"\']gh[pousr]_*|github_pat_*|glpat-*|xox[abprs]-*|sk-?*|[\"\']sk-?*|\
                AKIA????????????????*|AIza*|eyJ*.*.*|[\"\']eyJ*.*.*)
                    _tj_new="<redacted>" ;;
                -----BEGIN*|[\"\']-----BEGIN*) _tj_new="<redacted>"; _tj_rest=1 ;;
            esac
            if [ -n "${TERMIOS_JOURNAL_REDACT:-}" ]; then
                for _tj_p in $TERMIOS_JOURNAL_REDACT; do
                    # shellcheck disable=SC2254
                    case $_tj_w in $_tj_p) _tj_new="<redacted>" ;; esac
                done
            fi
        fi
        [ "$_tj_new" = "$_tj_w" ] || _tj_hit=1
        _tj_out="$_tj_out${_tj_out:+ }$_tj_new"
        _tj_prev=$_tj_w
    done
    [ "$_tj_shell" = zsh ] || [ -n "$_tj_nog" ] || set +f
    # Only a line that had something redacted is rebuilt from its words.
    [ -z "$_tj_hit" ] || _tj_r=$_tj_out
}

# The project journal for $PWD: the nearest ancestor with .termios-journal/.
_tj_findproj() {
    _tj_ppwd=$PWD
    _tj_proj=
    [ "${TERMIOS_JOURNAL_PROJECTS:-on}" != off ] || return 0
    _tj_d=$PWD
    while [ -n "$_tj_d" ]; do
        if [ -d "$_tj_d/.termios-journal" ]; then
            _tj_proj=$_tj_d/.termios-journal/journal.log
            return 0
        fi
        _tj_d=${_tj_d%/*}
    done
}

_tj_write() {
    printf '%s\n' "$1" >>"$_tj_log"
    # "termios-journal project init" creates the file with mode 600.
    if [ -n "$_tj_proj" ] && [ -f "$_tj_proj" ]; then
        printf '%s\n' "$1" >>"$_tj_proj" 2>/dev/null
    fi
}

_tj_exit() {
    [ -n "${_tj_sid:-}" ] || return 0
    "$_tj_bin" end "$_tj_sid" "$1" 2>/dev/null
    _tj_sid=
}

_tj_maybe_rotate() {
    # About one prompt in 256 checks the log size, in the background.
    if [ $((RANDOM % 256)) -eq 0 ]; then
        ("$_tj_bin" rotate --if-needed >/dev/null 2>&1 &)
    fi
}

case $_tj_shell in
bash)
    # Start of a command: the first DEBUG trap after a prompt. End: the
    # first thing PROMPT_COMMAND runs. No process is started per prompt.
    _tj_armed=
    _tj_t=
    _tj_histfile=$_tj_dir/.hist.$$
    if [ "${BASH_VERSINFO[0]}" -gt 5 ] || { [ "${BASH_VERSINFO[0]}" -eq 5 ] && [ "${BASH_VERSINFO[1]}" -ge 3 ]; }; then
        # bash 5.3 runs ${ cmd; } in the shell itself.
        eval '_tj_last_history() { local HISTTIMEFORMAT=; _tj_h=${ history 1; }; }'
    else
        _tj_last_history() {
            local HISTTIMEFORMAT=
            history 1 >"$_tj_histfile"
            IFS= read -r -d '' _tj_h <"$_tj_histfile"
            _tj_h=${_tj_h%"$_tj_nl"}
        }
    fi
    _tj_preexec() {
        [ -n "$_tj_armed" ] || return 0
        [ "$BASH_COMMAND" != _tj_precmd ] || return 0
        _tj_armed=
        _tj_last_history
        # "  123  text": a number that did not move means bash did not add
        # the line (ignorespace or ignoredups), so its text is unknown.
        _tj_h=${_tj_h#"${_tj_h%%[![:space:]]*}"}
        _tj_hn=${_tj_h%%[![:digit:]]*}
        _tj_h=${_tj_h#"$_tj_hn"}
        _tj_h=${_tj_h#  }
        if [ "$_tj_hn" = "${_tj_lasthn:-}" ]; then
            _tj_r="(not in the shell history)"
        else
            _tj_redact "$_tj_h"
        fi
        _tj_lasthn=$_tj_hn
        _tj_n=$((_tj_n + 1))
        _tj_t=${EPOCHREALTIME/[.,]/}
        [ "$PWD" = "$_tj_ppwd" ] || _tj_findproj
        _tj_esc "$PWD"
        _tj_ec=$_tj_e
        _tj_esc "$_tj_r"
        _tj_write "B$_tj_tab$_tj_sid$_tj_tab${EPOCHREALTIME/,/.}$_tj_tab$_tj_n$_tj_tab$_tj_ec$_tj_tab$_tj_e"
    }
    _tj_precmd() {
        local s=$?
        if [ -n "$_tj_t" ]; then
            local now=${EPOCHREALTIME/[.,]/}
            local d=$((now - _tj_t)) us
            printf -v us '%06d' $((d % 1000000))
            _tj_write "E$_tj_tab$_tj_sid$_tj_tab${EPOCHREALTIME/,/.}$_tj_tab$_tj_n$_tj_tab$s$_tj_tab$((d / 1000000)).$us"
            _tj_t=
            _tj_maybe_rotate
        fi
        _tj_armed=1
        return $s
    }
    _tj_lasthn=
    _tj_last_history
    _tj_h=${_tj_h#"${_tj_h%%[![:space:]]*}"}
    _tj_lasthn=${_tj_h%%[![:digit:]]*}
    case ${PROMPT_COMMAND:-} in
        *_tj_precmd*) ;;
        *) PROMPT_COMMAND="_tj_precmd${PROMPT_COMMAND:+;$PROMPT_COMMAND}" ;;
    esac
    trap '_tj_preexec' DEBUG
    [ -n "$(trap -p EXIT)" ] || trap '_tj_exit exit' EXIT
    trap '_tj_exit hangup; exit 129' HUP
    trap '_tj_exit terminated; exit 143' TERM
    _tj_armed=1
    ;;
zsh)
    zmodload zsh/datetime 2>/dev/null
    autoload -Uz add-zsh-hook
    _tj_t=
    _tj_preexec() {
        _tj_redact "$1"
        _tj_n=$((_tj_n + 1))
        _tj_t=$EPOCHREALTIME
        [ "$PWD" = "$_tj_ppwd" ] || _tj_findproj
        _tj_esc "$PWD"
        _tj_ec=$_tj_e
        _tj_esc "$_tj_r"
        _tj_write "B$_tj_tab$_tj_sid$_tj_tab$_tj_t$_tj_tab$_tj_n$_tj_tab$_tj_ec$_tj_tab$_tj_e"
    }
    _tj_precmd() {
        local s=$?
        if [ -n "$_tj_t" ]; then
            local now=$EPOCHREALTIME d
            printf -v d '%.6f' $((now - _tj_t))
            _tj_write "E$_tj_tab$_tj_sid$_tj_tab$now$_tj_tab$_tj_n$_tj_tab$s$_tj_tab$d"
            _tj_t=
            _tj_maybe_rotate
        fi
        return $s
    }
    _tj_zshexit() { _tj_exit exit; }
    add-zsh-hook preexec _tj_preexec
    add-zsh-hook precmd _tj_precmd
    add-zsh-hook zshexit _tj_zshexit
    trap '_tj_exit hangup; exit 129' HUP
    trap '_tj_exit terminated; exit 143' TERM
    ;;
ash)
    # BusyBox ash has no hook before a command, so one record is written at
    # each prompt, after the command, from the prompt's command
    # substitution: a fork with no exec. The time is read from
    # /proc/uptime (ash has no clock variable); termios-journal converts it
    # with the session's start record. The text is the last line of the
    # history file, which ash writes before running each command. The last
    # field says whether the history file changed since the previous prompt
    # (to the second), which tells a repeated command from an empty line.
    _tj_hist=${HISTFILE:-${HOME:-/root}/.ash_history}
    _tj_stamp=$_tj_dir/.prompt.$$
    _tj_ash_prompt() {
        _tj_s=$?
        _tj_u=
        # termios-journal start checked that this read returns (it blocks
        # in the TermiOS guest; then the time is left out).
        [ -z "$_tj_uptime_ok" ] || read -r _tj_u _tj_x </proc/uptime 2>/dev/null
        _tj_r=
        if [ "${TERMIOS_JOURNAL_ASH_TEXT:-none}" = tail ] && [ -f "$_tj_hist" ]; then
            _tj_h=$(tail -n 1 "$_tj_hist" 2>/dev/null)
            _tj_redact "$_tj_h"
        fi
        _tj_new=0
        [ "$_tj_hist" -nt "$_tj_stamp" ] && _tj_new=1
        : >"$_tj_stamp"
        _tj_findproj
        _tj_esc "$PWD"
        _tj_ec=$_tj_e
        _tj_esc "$_tj_r"
        _tj_write "C$_tj_tab$_tj_sid${_tj_tab}u$_tj_u$_tj_tab$_tj_s$_tj_tab$_tj_ec$_tj_tab$_tj_e$_tj_tab$_tj_new"
        _tj_maybe_rotate
    }
    PS1='$(_tj_ash_prompt)'"${PS1:-\$ }"
    trap '_tj_exit exit' EXIT
    trap '_tj_exit hangup; exit 129' HUP
    trap '_tj_exit terminated; exit 143' TERM
    ;;
esac
