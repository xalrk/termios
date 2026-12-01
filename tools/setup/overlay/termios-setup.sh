# Installed by TermiOS as /etc/profile.d/termios-setup.sh. Prints one hint at
# login until termios-setup base has been applied once.
if [ ! -e /var/lib/termios-setup/applied/base ] && [ -x /usr/local/bin/termios-setup ]; then
    case $- in
        *i*) echo 'New here? termios-setup base sets up packages, a shell, Git and common tools (termios-setup list for more).' ;;
    esac
fi
