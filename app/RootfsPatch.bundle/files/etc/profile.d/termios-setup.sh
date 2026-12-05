# Installed by Termios as /etc/profile.d/termios-setup.sh. Prints one hint at
# login until termios setup base has been applied once.
if [ ! -e /var/lib/termios-setup/applied/base ] && [ -x /usr/local/bin/termios-setup ]; then
    case $- in
        *i*) echo 'New here? termios setup base sets up packages, a shell, Git and common tools (termios setup list for more).' ;;
    esac
fi
# termios keep (docs/KEEP.md): in the first interactive shell after kept
# programs stopped, one line each on how to resume them. Only shell built-ins
# run unless something is kept and tmux and termios-keep are installed.
case $- in
    *i*)
        termios_keep_state=${XDG_STATE_HOME:-${HOME:-/root}/.local/state}/termios/keep
        if [ -d "$termios_keep_state" ] && [ ! -e "$termios_keep_state/.hinted" ] &&
                [ -x /usr/local/bin/termios-keep ] && command -v tmux >/dev/null 2>&1; then
            /usr/local/bin/termios-keep _login
        fi
        unset termios_keep_state ;;
esac
