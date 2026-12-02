#!/bin/sh
# Runs inside the Alpine guest. Starts one display stack, writes
# $DIR/NAME.ready when its clients have been launched, keeps everything
# running until the runner creates $DIR/NAME.stop (or LIMIT seconds pass),
# then stops it. Usage: scenario.sh NAME
NAME="$1"
DIR=/mnt/host/gui
LIMIT="${LIMIT:-900}"
exec >>"$DIR/$NAME.guest.log" 2>&1
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
export XDG_RUNTIME_DIR=/tmp/xdg-$NAME
mkdir -p "$XDG_RUNTIME_DIR" && chmod 0700 "$XDG_RUNTIME_DIR"

T0=$(cut -d' ' -f1 /proc/uptime 2>/dev/null || date +%s)
note() { printf '[%s] %s\n' "$(cut -d' ' -f1 /proc/uptime 2>/dev/null || date +%s)" "$*"; }
PIDS=""
bg() { "$@" & PIDS="$PIDS $!"; note "started $1 (pid $!)"; }
ready() { note READY; echo "$*" >"$DIR/$NAME.ready"; }
# result ITEM STATUS DETAIL: one row in the runner's results table.
result() { note "RESULT $1: $2 $3"; }
now() { cut -d' ' -f1 /proc/uptime 2>/dev/null || date +%s; }
since() { awk -v a="$1" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }'; }
alive() { kill -0 "$1" 2>/dev/null; }
wait_stop() {
    i=0
    while [ ! -e "$DIR/$NAME.stop" ] && [ $i -lt "$LIMIT" ]; do sleep 1; i=$((i + 1)); done
}
cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    sleep 2
    for p in $PIDS; do kill -9 "$p" 2>/dev/null; done
    note "stopped"
}
# wait_for PATH SECONDS: wait for a file or socket to appear.
wait_for() {
    i=0
    while [ ! -e "$1" ] && [ $i -lt $(($2 * 5)) ]; do sleep 0.2; i=$((i + 1)); done
    if [ -e "$1" ]; then note "appeared: $1"; return 0; fi
    note "did not appear within $2 s: $1"; return 1
}
# wait_x DISPLAY SECONDS: wait until an X client can connect. Each attempt
# is bounded, since a client that never gets an answer blocks forever.
wait_x() {
    t=$(now)
    i=0
    while [ $i -lt "$2" ]; do
        if timeout -s KILL 15 xdpyinfo -display "$1" >/dev/null 2>&1; then
            result "X server answers on DISPLAY=$1" works "after $(since "$t") s"
            return 0
        fi
        sleep 1; i=$((i + 15))
    done
    result "X server answers on DISPLAY=$1" fails "no answer within $2 s (each xdpyinfo attempt killed after 15 s)"
    return 1
}

# try_x DISPLAY: one bounded client connection, recorded.
try_x() {
    t=$(now)
    if out=$(timeout -s KILL 30 xdpyinfo -display "$1" 2>&1); then
        result "X client connects via DISPLAY=$1" works "$(since "$t") s; $(echo "$out" | grep -m1 dimensions)"
        return 0
    fi
    rc=$?
    if [ $rc -eq 137 ] || [ $rc -eq 124 ]; then
        result "X client connects via DISPLAY=$1" hang "xdpyinfo got no answer in 30 s"
    else
        result "X client connects via DISPLAY=$1" fails "$(echo "$out" | tail -n 1)"
    fi
    return 1
}

x_clients() {
    export DISPLAY="$1"
    t=$(now)
    xsetroot -solid '#204060' && note "xsetroot done" || note "xsetroot failed"
    bg xterm -bg '#ff00ff' -fg black -geometry 60x12+40+40 -e /bin/sh
    bg xclock -update 1 -geometry 160x160+700+40
    bg xeyes -geometry 160x120+700+260
    sleep 5
    for p in $PIDS; do alive "$p" || note "process $p exited early"; done
    for w in xterm xclock xeyes; do
        if timeout -s KILL 30 xwininfo -root -tree 2>/dev/null | grep -q "\"$w\""; then
            result "$w window mapped" works "within $(since "$t") s of starting the clients"
        else
            result "$w window mapped" fails "$(tail -n 2 "$DIR/$NAME.guest.log" | tr '\n' ' ')"
        fi
    done
}

case "$NAME" in
xvnc)
    # Default listeners (path and abstract Unix sockets) plus TCP, so each
    # client transport can be tried.
    bg Xvnc :1 -geometry 1024x768 -depth 24 -rfbport 5901 -localhost -SecurityTypes None -AlwaysShared -listen tcp
    sleep 5
    XD=""
    for d in 127.0.0.1:1 unix:1 :1; do
        try_x "$d" && [ -z "$XD" ] && XD="$d"
    done
    [ -n "$XD" ] && x_clients "$XD"
    ready 5901
    ;;
xvnc-nolocal)
    # Without the abstract-namespace listener, clients fall back to the path socket.
    mkdir -p /root/.vnc
    echo termios1 | vncpasswd -f >/root/.vnc/passwd && chmod 600 /root/.vnc/passwd
    bg Xvnc :2 -geometry 800x600 -depth 24 -rfbport 5902 -localhost -nolisten local -SecurityTypes VncAuth -PasswordFile /root/.vnc/passwd
    wait_x :2 120 && x_clients :2
    ready 5902
    ;;
xvfb-x11vnc)
    bg Xvfb :3 -screen 0 1024x768x24 -nolisten tcp -nolisten local
    wait_x :3 120 && x_clients :3
    bg x11vnc -display :3 -rfbport 5903 -localhost -nopw -forever -shared
    sleep 5
    ready 5903
    ;;
xvfb-x11vnc-noshm)
    bg Xvfb :4 -screen 0 1024x768x24 -nolisten tcp -nolisten local
    wait_x :4 120 && x_clients :4
    bg x11vnc -display :4 -rfbport 5904 -localhost -nopw -forever -shared -noshm
    sleep 5
    ready 5904
    ;;
weston)
    bg weston --backend=headless --width=800 --height=600 --socket=wl-test --idle-time=0
    if wait_for "$XDG_RUNTIME_DIR/wl-test" 120; then
        result "weston headless socket" works "$XDG_RUNTIME_DIR/wl-test"
        WAYLAND_DISPLAY=wl-test bg weston-simple-shm
        sleep 15
        last=${PIDS##* }
        if alive "$last"; then result "weston-simple-shm (wl_shm client)" works "running after 15 s"
        else wait "$last"; result "weston-simple-shm (wl_shm client)" fails "exited with $?"; fi
    else
        result "weston headless socket" fails "$(grep -iE 'error|fail' "$DIR/$NAME.guest.log" | tail -n 2 | tr '\n' ' ')"
    fi
    ready none
    ;;
sway-wayvnc)
    printf 'output HEADLESS-1 resolution 1024x768\nexec foot\n' >"$XDG_RUNTIME_DIR/sway.conf"
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 bg sway -c "$XDG_RUNTIME_DIR/sway.conf"
    if wait_for "$XDG_RUNTIME_DIR/wayland-1" 180; then
        result "sway headless socket" works "wayland-1"
        sleep 5
        WAYLAND_DISPLAY=wayland-1 bg wayvnc -o HEADLESS-1 127.0.0.1 5905
    else
        result "sway headless socket" fails "$(grep -iE 'error|fail' "$DIR/$NAME.guest.log" | tail -n 2 | tr '\n' ' ')"
    fi
    ready 5905
    ;;
cage-wayvnc)
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 bg cage -- foot
    if wait_for "$XDG_RUNTIME_DIR/wayland-0" 180; then
        result "cage headless socket" works "wayland-0"
        sleep 5
        WAYLAND_DISPLAY=wayland-0 bg wayvnc 127.0.0.1 5906
    else
        result "cage headless socket" fails "$(grep -iE 'error|fail' "$DIR/$NAME.guest.log" | tail -n 2 | tr '\n' ' ')"
    fi
    ready 5906
    ;;
toolkits)
    bg Xvnc :7 -geometry 1024x768 -depth 24 -rfbport 5907 -localhost -nolisten local -SecurityTypes None
    if wait_x :7 120; then
        export DISPLAY=:7
        timeout -s KILL 30 xsetroot -solid '#204060'
        printf 'wm title . Tk\nwm geometry . +20+20\n. configure -background "#ff00ff"\nlabel .l -text "Tk on Termios" -background "#ff00ff"\npack .l -padx 60 -pady 40\n' >/tmp/hello.tcl
        t=$(now); bg wish /tmp/hello.tcl
        i=0; while [ $i -lt 60 ] && ! timeout -s KILL 20 xwininfo -root -tree 2>/dev/null | grep -q '"Tk"'; do sleep 2; i=$((i + 2)); done
        if timeout -s KILL 20 xwininfo -root -tree 2>/dev/null | grep -q '"Tk"'; then result "Tk (wish) window" works "mapped after $(since "$t") s"
        else result "Tk (wish) window" fails "no window after $(since "$t") s"; fi
        t=$(now); bg zenity --info --text 'GTK on Termios' --title GTK
        i=0; while [ $i -lt 120 ] && ! timeout -s KILL 20 xwininfo -root -tree 2>/dev/null | grep -q '"GTK"'; do sleep 3; i=$((i + 3)); done
        if timeout -s KILL 20 xwininfo -root -tree 2>/dev/null | grep -q '"GTK"'; then result "GTK 3 (zenity) window" works "mapped after $(since "$t") s"
        else result "GTK 3 (zenity) window" fails "no window after $(since "$t") s; $(grep -iE 'gtk|gdk|error' "$DIR/$NAME.guest.log" | tail -n 2 | tr '\n' ' ')"; fi
        LIBGL_ALWAYS_SOFTWARE=1 timeout -s KILL 60 glxinfo -B >/tmp/glxinfo.txt 2>&1
        result "glxinfo -B (Mesa software)" "$(grep -q 'OpenGL renderer' /tmp/glxinfo.txt && echo works || echo fails)" "$(grep -E 'OpenGL renderer|OpenGL version|rror' /tmp/glxinfo.txt | head -n 3 | tr '\n' ' ')"
        LIBGL_ALWAYS_SOFTWARE=1 timeout -s KILL 45 glxgears -geometry 300x300+700+400 >/tmp/gears.txt 2>&1
        result "glxgears (Mesa software)" "$(grep -q 'frames in' /tmp/gears.txt && echo works || echo fails)" "$(grep -E 'frames in|rror' /tmp/gears.txt | head -n 4 | tr '\n' ' ')"
    fi
    ready 5907
    ;;
novnc)
    bg Xvnc :8 -geometry 1024x768 -depth 24 -rfbport 5908 -localhost -nolisten local -SecurityTypes None
    wait_x :8 120 && x_clients :8
    web=/usr/share/novnc
    [ -f "$web/vnc.html" ] || web=$(dirname "$(find /usr/share -name vnc.html 2>/dev/null | head -1)")
    note "noVNC files in $web"
    bg websockify --web "$web" 127.0.0.1:6080 127.0.0.1:5908
    sleep 5
    ready 5908
    ;;
tool)
    t=$(now)
    if timeout -s KILL 300 termios-gui start --size 1024x768; then result "termios-gui start" works "$(since "$t") s"
    else result "termios-gui start" fails "exit $?; $(tail -n 3 /tmp/termios-gui-0/server.log 2>/dev/null | tr '\n' ' ')"; fi
    termios-gui status
    termios-gui url >"$DIR/tool.url" && note "url: $(sed 's/password=.*/password=.../' "$DIR/tool.url")"
    termios-gui run -- xterm -bg '#ff00ff' -fg black -geometry 60x12+40+40 -e /bin/sh
    termios-gui run -- xclock -update 1 -geometry 160x160+700+40
    sleep 5
    XD=$(termios-gui display)
    # Clipboard bridging with a file standing in for /dev/clipboard.
    echo "from-app-clipboard" >/tmp/fake-clipboard
    if TERMIOS_CLIPBOARD=/tmp/fake-clipboard timeout -s KILL 60 termios-gui paste; then
        got=$(DISPLAY=$XD timeout -s KILL 30 xclip -o -selection clipboard 2>&1)
        result "termios-gui paste (app clipboard to X)" "$([ "$got" = from-app-clipboard ] && echo works || echo fails)" "X clipboard: $got"
    else result "termios-gui paste (app clipboard to X)" fails "exit $?"; fi
    printf 'from-x-selection' | DISPLAY=$XD timeout -s KILL 30 xclip -i -selection clipboard
    if TERMIOS_CLIPBOARD=/tmp/fake-clipboard timeout -s KILL 60 termios-gui copy; then
        result "termios-gui copy (X to app clipboard)" "$(grep -q from-x-selection /tmp/fake-clipboard && echo works || echo fails)" "file: $(cat /tmp/fake-clipboard)"
    else result "termios-gui copy (X to app clipboard)" fails "exit $?"; fi
    ready "$(termios-gui port)"
    wait_stop
    if termios-gui stop; then result "termios-gui stop" works "$(termios-gui status)"; else result "termios-gui stop" fails "exit $?"; fi
    exit 0
    ;;
*)
    note "unknown scenario $NAME"; exit 2 ;;
esac

wait_stop
cleanup
