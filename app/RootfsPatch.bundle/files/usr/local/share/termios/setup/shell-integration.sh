# Shell integration for the Termios terminal, read by interactive shells from
# the blocks that termios setup base writes (~/.shrc, ~/.zshrc). It prints
# marks that the terminal takes out of the text:
#
#   OSC 7        the working directory, for New Session Here (ash, bash, zsh)
#   OSC 133 A    a prompt starts                              (bash, zsh)
#   OSC 133 C    a command's output starts                    (bash, zsh)
#   OSC 133 D    the command ended, with its exit status      (bash, zsh)
#
# With the marks, Termios jumps between prompts and copies the last output.
# BusyBox ash can run nothing between Enter and the command, so it has no
# place for the C mark. The others alone would make Termios show every
# running program as "waiting at the prompt", so ash gets only the directory.
#
# The prompt looks as before, and the user's own prompt, PROMPT_COMMAND, PS0,
# precmd, and preexec stay in use. TERMIOS_SHELL_INTEGRATION=off, set before
# this file is read, turns it off.
# shellcheck shell=sh disable=SC3024,SC3028,SC3030,SC3054,SC2034,SC2154

# Whether this shell's terminal is Termios's own: not a pipe or a file, not
# another terminal in between (ssh, tmux, screen, an editor's terminal).
_termios_own_terminal() {
    [ -t 2 ] && [ "${TERM_PROGRAM-}" = Termios ] || return 1
    case ${TERM-} in xterm*) ;; *) return 1 ;; esac
    [ -z "${SSH_CONNECTION-}${SSH_CLIENT-}${SSH_TTY-}${TMUX-}${STY-}" ] || return 1
    [ -z "${VIM_TERMINAL-}${NVIM-}${INSIDE_EMACS-}" ] || return 1
    # su and sudo drop those variables: the programs above this shell tell.
    _termios_p=$PPID
    while [ "$_termios_p" -gt 1 ] 2>/dev/null; do
        _termios_next=0
        while read -r _termios_k _termios_v; do
            case $_termios_k in
                Name:)
                    case $_termios_v in
                        sshd*|dropbear*|tmux*|screen*|SCREEN*|mosh-server*) return 1 ;;
                    esac ;;
                PPid:) _termios_next=$_termios_v; break ;;
            esac
        done 2>/dev/null < "/proc/$_termios_p/status"
        _termios_p=$_termios_next
    done
    return 0
}

# Sets _termios_d to the working directory as a URL has it. A name with
# other characters is written byte by byte.
_termios_directory() {
    _termios_d=$PWD
    case $PWD in *[!A-Za-z0-9/._~-]*) ;; *) return 0 ;; esac
    # shellcheck disable=SC3043
    local LC_ALL=C rest=$PWD char code
    _termios_d=
    while [ -n "$rest" ]; do
        char=${rest%"${rest#?}"}
        rest=${rest#?}
        case $char in
            [A-Za-z0-9/._~-]) _termios_d=$_termios_d$char ;;
            *)
                # shellcheck disable=SC3045
                printf -v code '%d' "'$char"
                # shellcheck disable=SC3045
                printf -v code '%%%02X' "$((code & 255))"
                _termios_d=$_termios_d$code ;;
        esac
    done
}

# Before each prompt. Keeps $? for the prompt and for hooks that follow.
_termios_prompt() {
    _termios_status=$?
    if [ -t 2 ]; then
        _termios_directory
        printf '\033]133;D;%s\007\033]7;file://%s\007\033]133;A\007' "$_termios_status" "$_termios_d" >&2
    fi
    if [ -n "${BASH_VERSION-}" ]; then
        # bash prints PS0 between Enter and the command. It is set here, so
        # that no C mark is sent where another PROMPT_COMMAND took the place
        # of this one.
        case ${PS0-} in
            *'133;C'*) ;;
            *) PS0=${PS0-}'\e]133;C\a' ;;
        esac
    fi
    return "$_termios_status"
}

# zsh: before each command.
_termios_command() {
    [ ! -t 2 ] || printf '\033]133;C\007' >&2
}

case $- in
    *i*)
        if [ "${TERMIOS_SHELL_INTEGRATION-}" = off ] || ! _termios_own_terminal; then
            :
        elif [ -n "${ZSH_VERSION-}" ]; then
            autoload -Uz add-zsh-hook
            add-zsh-hook precmd _termios_prompt
            add-zsh-hook preexec _termios_command
        elif [ -n "${BASH_VERSION-}" ]; then
            # First in the list, so that $? is still the command's. The
            # list is an array where the user made it one (bash 5.1).
            # shellcheck disable=SC2016
            case "${PROMPT_COMMAND[*]-}" in
                *_termios_prompt*) ;;
                *) eval '
                    if [[ ${PROMPT_COMMAND@a} == *a* ]]; then
                        PROMPT_COMMAND=(_termios_prompt "${PROMPT_COMMAND[@]}")
                    else
                        PROMPT_COMMAND="_termios_prompt${PROMPT_COMMAND:+; $PROMPT_COMMAND}"
                    fi' ;;
            esac
        else
            # ash expands variables in its prompt, without another process.
            # A name that a URL has to spell differently, or that holds a
            # control character, is left out: Termios then keeps the last
            # directory it was told.
            _termios_odd='*[%\\[:cntrl:]]*'
            case ${PS1-} in
                *_termios_odd*) ;;
                *) PS1='\[\e]7;file://${PWD%%$_termios_odd}\a\]'${PS1-} ;;
            esac
        fi ;;
esac
unset _termios_p _termios_next _termios_k _termios_v
unset -f _termios_own_terminal
