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
# wait_x DISPLAY SECONDS: wait until an X client can connect.
wait_x() {
    i=0
    while [ $i -lt "$2" ]; do
        if DISPLAY="$1" xdpyinfo >/dev/null 2>&1; then note "X display $1 answers"; return 0; fi
        sleep 1; i=$((i + 1))
    done
    note "X display $1 did not answer within $2 s"; return 1
}

x_clients() {
    export DISPLAY="$1"
    xsetroot -solid '#204060' && note "xsetroot done" || note "xsetroot failed"
    bg xterm -bg '#ff00ff' -fg black -geometry 60x12+40+40 -e /bin/sh
    bg xclock -update 1 -geometry 160x160+700+40
    bg xeyes -geometry 160x120+700+260
    sleep 5
    for p in $PIDS; do alive "$p" || note "process $p exited early"; done
    xwininfo -root -tree 2>&1 | grep -E '"(xterm|xclock|xeyes)"' | head -5
}

case "$NAME" in
xvnc)
    bg Xvnc :1 -geometry 1024x768 -depth 24 -rfbport 5901 -localhost -SecurityTypes None -AlwaysShared
    wait_x :1 120 && x_clients :1
    ready 5901
    ;;
xvnc-auth)
    mkdir -p /root/.vnc
    echo termios1 | vncpasswd -f >/root/.vnc/passwd && chmod 600 /root/.vnc/passwd
    bg Xvnc :2 -geometry 800x600 -depth 24 -rfbport 5902 -localhost -SecurityTypes VncAuth -PasswordFile /root/.vnc/passwd
    wait_x :2 120 && x_clients :2
    ready 5902
    ;;
xvfb-x11vnc)
    bg Xvfb :3 -screen 0 1024x768x24 -nolisten tcp
    wait_x :3 120 && x_clients :3
    bg x11vnc -display :3 -rfbport 5903 -localhost -nopw -forever -shared -quiet
    sleep 3
    ready 5903
    ;;
xvfb-x11vnc-noshm)
    bg Xvfb :4 -screen 0 1024x768x24 -nolisten tcp
    wait_x :4 120 && x_clients :4
    bg x11vnc -display :4 -rfbport 5904 -localhost -nopw -forever -shared -noshm -quiet
    sleep 3
    ready 5904
    ;;
weston)
    bg weston --backend=headless --width=800 --height=600 --socket=wl-test --idle-time=0
    if wait_for "$XDG_RUNTIME_DIR/wl-test" 120; then
        WAYLAND_DISPLAY=wl-test bg weston-simple-shm
        sleep 15
        last=${PIDS##* }
        if alive "$last"; then note "RESULT weston-simple-shm running after 15 s"; else wait "$last"; note "RESULT weston-simple-shm exited with $?"; fi
        WAYLAND_DISPLAY=wl-test timeout 60 weston-terminal --shell=/bin/sh >/dev/null 2>&1 &
        PIDS="$PIDS $!"
    fi
    ready none
    ;;
sway-wayvnc)
    printf 'output HEADLESS-1 resolution 1024x768\nexec foot\n' >"$XDG_RUNTIME_DIR/sway.conf"
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 bg sway -c "$XDG_RUNTIME_DIR/sway.conf"
    if wait_for "$XDG_RUNTIME_DIR/wayland-1" 180; then
        sleep 5
        WAYLAND_DISPLAY=wayland-1 bg wayvnc -o HEADLESS-1 127.0.0.1 5905
    fi
    ready 5905
    ;;
cage-wayvnc)
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 bg cage -- foot
    if wait_for "$XDG_RUNTIME_DIR/wayland-0" 180; then
        sleep 5
        WAYLAND_DISPLAY=wayland-0 bg wayvnc 127.0.0.1 5906
    fi
    ready 5906
    ;;
toolkits)
    bg Xvnc :7 -geometry 1024x768 -depth 24 -rfbport 5907 -localhost -SecurityTypes None
    if wait_x :7 120; then
        export DISPLAY=:7
        xsetroot -solid '#204060'
        printf 'wm title . Tk\n. configure -background "#ff00ff"\nlabel .l -text "Tk on TermiOS" -background "#ff00ff"\npack .l -padx 60 -pady 40\n' >/tmp/hello.tcl
        s=$(date +%s); bg wish /tmp/hello.tcl
        sleep 20
        last=${PIDS##* }
        if alive "$last"; then note "RESULT tk wish running after 20 s"; else wait "$last"; note "RESULT tk wish exited with $?"; fi
        bg zenity --info --text 'GTK on TermiOS' --title GTK
        sleep 60
        last=${PIDS##* }
        if alive "$last"; then note "RESULT gtk zenity running after 60 s"; else wait "$last"; note "RESULT gtk zenity exited with $?"; fi
        xwininfo -root -tree 2>&1 | grep -iE 'zenity|tk|GTK' | head -5
        LIBGL_ALWAYS_SOFTWARE=1 bg sh -c 'glxgears -info -geometry 300x300+700+400 2>&1 | head -40'
        sleep 40
        note "glxgears output so far:"; true
    fi
    ready 5907
    ;;
novnc)
    bg Xvnc :8 -geometry 1024x768 -depth 24 -rfbport 5908 -localhost -SecurityTypes None
    wait_x :8 120 && x_clients :8
    web=/usr/share/novnc
    [ -d "$web" ] || web=$(dirname "$(find / -name vnc.html -path '*novnc*' 2>/dev/null | head -1)")
    note "noVNC files in $web"
    bg websockify --web "$web" 127.0.0.1:6080 127.0.0.1:5908
    sleep 5
    ready 5908
    ;;
tool)
    termios-gui start --size 1024x768 && note "termios-gui start ok" || note "termios-gui start failed: $?"
    termios-gui status
    termios-gui url >"$DIR/tool.url" && note "url: $(cat "$DIR/tool.url")"
    termios-gui run -- xterm -bg '#ff00ff' -fg black -geometry 60x12+40+40 -e /bin/sh
    termios-gui run -- xclock -update 1 -geometry 160x160+700+40
    sleep 5
    # Clipboard bridging with a file standing in for /dev/clipboard.
    echo "from-app-clipboard" >/tmp/fake-clipboard
    TERMIOS_CLIPBOARD=/tmp/fake-clipboard termios-gui paste && note "paste ok"
    note "X clipboard now: $(DISPLAY=$(termios-gui display) xclip -o -selection clipboard 2>&1)"
    printf 'from-x-selection' | DISPLAY=$(termios-gui display) xclip -i -selection clipboard
    TERMIOS_CLIPBOARD=/tmp/fake-clipboard termios-gui copy && note "copy ok: $(cat /tmp/fake-clipboard)"
    ready "$(termios-gui port)"
    wait_stop
    termios-gui stop && note "termios-gui stop ok"
    termios-gui status
    exit 0
    ;;
*)
    note "unknown scenario $NAME"; exit 2 ;;
esac

wait_stop
cleanup
