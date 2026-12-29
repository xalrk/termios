# Installed by Termios as /etc/profile.d/termios-setup.sh. Prints one hint at
# login until termios setup base has been applied once.
if [ ! -e /var/lib/termios-setup/applied/base ] && [ -x /usr/local/bin/termios-setup ]; then
    case $- in
        *i*)
            # Installing packages needs root.
            termios_setup_as=sudo
            [ "$(id -u)" = 0 ] && termios_setup_as=
            echo "New here? ${termios_setup_as:+$termios_setup_as }termios setup base sets up packages, a shell, Git, and common tools (termios setup list shows more)."
            unset termios_setup_as ;;
    esac
fi
# termios keep (docs/KEEP.md): in the first interactive shell of an app
# launch, one line for each kept program that was stopped, on how to resume
# it. termios-keep runs at most once per launch (/run/termios/launch-id,
# which .hinted then holds); later shells read two short files with
# built-ins. Without a launch id, once until a kept program starts again.
case $- in
    *i*)
        termios_keep_state=${XDG_STATE_HOME:-${HOME:-/root}/.local/state}/termios/keep
        if [ -d "$termios_keep_state" ] && [ -x /usr/local/bin/termios-keep ]; then
            termios_keep_launch='' termios_keep_hinted=''
            { read -r termios_keep_launch < /run/termios/launch-id; } 2>/dev/null
            if [ -n "$termios_keep_launch" ]; then
                { read -r termios_keep_hinted < "$termios_keep_state/.hinted"; } 2>/dev/null
                [ "$termios_keep_hinted" = "$termios_keep_launch" ]
            else
                [ -e "$termios_keep_state/.hinted" ]
            fi || { command -v tmux >/dev/null 2>&1 && /usr/local/bin/termios-keep _login; }
            unset termios_keep_launch termios_keep_hinted
        fi
        unset termios_keep_state ;;
esac
