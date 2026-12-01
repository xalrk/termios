#!/usr/bin/env bash
# Graphical output in the Alpine guest under the emulator CLI: X and Wayland
# servers with a VNC endpoint, captured from the runner with tests/gui/rfb.py,
# and the noVNC viewer captured with headless Chromium.
#
#   xvnc-smoke.sh prepare        Alpine fakefs ($OUT/fs-gui), install packages in the guest
#   xvnc-smoke.sh probes         kernel probes (musl build) for the display-server features
#   xvnc-smoke.sh servers        X/Wayland scenarios, frames, latency and CPU
#   xvnc-smoke.sh viewer         noVNC + websockify, screenshot from headless Chromium
#   xvnc-smoke.sh tool           tools/guest/termios-gui end to end
set -uo pipefail
. "$(dirname "$0")/../distro/lib.sh"

FS="${FS:-$OUT/fs-gui}"
G="$SHARE/gui"
FRAMES="$OUT/frames"
mkdir -p "$G" "$FRAMES"
cp "$REPO/tests/gui/scenario.sh" "$G/scenario.sh"

prepare() {
    local stage="$OUT/stage-gui"
    sudo rm -rf "$stage"
    stage_alpine "$stage" || { record setup alpine-rootfs fails "download or checksum failed"; exit 1; }
    sudo install -m 0755 "$REPO/tools/guest/termios-gui" "$stage/usr/local/bin/termios-gui"
    make_fakefs "$stage" "$FS"
    sudo rm -rf "$stage"
    record setup fakefs works "$(du -sh "$FS" | cut -f1) on the host"
    check apk-x11 packages "apk add X servers, VNC servers and X clients" 1800 \
        'apk add --no-cache xvfb x11vnc tigervnc xterm xeyes xclock xsetroot xdpyinfo xwininfo xdotool xclip xsel xauth font-misc-misc font-cursor-misc 2>&1 | tail -n 3' 'OK:'
    check apk-novnc packages "apk add novnc websockify" 1800 'apk add --no-cache novnc websockify 2>&1 | tail -n 3' 'OK:'
    check apk-wayland packages "apk add weston sway wayvnc cage foot" 1800 \
        'apk add --no-cache weston weston-backend-headless weston-clients weston-terminal weston-shell-desktop sway wayvnc cage foot font-dejavu 2>&1 | tail -n 3' 'OK:'
    check apk-toolkits packages "apk add tk zenity mesa-utils mesa-dri-gallium" 1800 \
        'apk add --no-cache tk zenity mesa-utils mesa-dri-gallium 2>&1 | tail -n 3' 'OK:'
    check apk-build packages "apk add build-base (for the probe)" 1800 'apk add --no-cache build-base 2>&1 | tail -n 2' 'OK:'
    check disk-usage packages "installed size" 300 'du -sh /usr 2>/dev/null; apk info -s xvfb tigervnc x11vnc novnc websockify sway weston mesa-dri-gallium 2>/dev/null | grep -A1 installed | grep -v "^--" | paste - - | head -12'
}

probes() {
    mkdir -p "$SHARE/probe"
    cp "$REPO/tests/distro/sysprobe.c" "$SHARE/probe/"
    gcc -O1 -pthread "$REPO/tests/distro/sysprobe.c" -o "$OUT/sysprobe-native-gcc" && "$OUT/sysprobe-native-gcc" >"$OUT/sysprobe-native-glibc.txt" 2>&1
    check probe-musl gui "kernel probe (musl, Alpine)" 900 \
        'cd /tmp && gcc -O1 -pthread /mnt/host/probe/sysprobe.c -o sysprobe && ./sysprobe' 'PROBE proc_sys_dev_paths'
    [ -f "$LOGS/probe-musl.out" ] && python3 -I "$REPO/tests/distro/probe-table.py" "$OUT/sysprobe-native-glibc.txt" "$LOGS/probe-musl.out" kernel-musl >>"$RESULTS"
}

# CPU seconds (user+system) used so far by a host process and its threads.
cpu_seconds() {
    awk -v hz="$(getconf CLK_TCK)" '{print ($14 + $15) / hz}' "/proc/$1/stat" 2>/dev/null || echo 0
}

# start_scenario NAME: start the guest in the background; sets GPID.
start_scenario() {
    local name="$1"
    rm -f "$G/$name".*
    GSTART=$(date +%s.%N)
    ISH_BIND_MOUNTS="/mnt/host=$SHARE:rw" "$ISH" -f "$FS" /bin/sh /mnt/host/gui/scenario.sh "$name" \
        </dev/null >"$LOGS/gui-$name.out" 2>&1 666>"$LOGS/gui-$name.klog" &
    GPID=$!
}

# wait_ready NAME SECONDS: wait for the ready marker; prints seconds taken.
wait_ready() {
    local i=0
    while [ ! -e "$G/$1.ready" ] && [ $i -lt "$2" ] && kill -0 "$GPID" 2>/dev/null; do sleep 1; i=$((i + 1)); done
    [ -e "$G/$1.ready" ]
}

stop_scenario() {
    local name="$1" i=0
    touch "$G/$name.stop"
    while kill -0 "$GPID" 2>/dev/null && [ $i -lt 40 ]; do sleep 1; i=$((i + 1)); done
    kill -9 "$GPID" 2>/dev/null
    wait "$GPID" 2>/dev/null
    cp "$G/$name.guest.log" "$LOGS/gui-$name.guest.log" 2>/dev/null
}

guest_log_tail() { grep -v '^[[:space:]]*$' "$G/$1.guest.log" 2>/dev/null | tail -n "${2:-4}" | tr '\n' ' '; }

# json_get FILE KEY
json_get() { python3 -I -c 'import json,sys; v=json.load(open(sys.argv[1])).get(sys.argv[2]); print("" if v is None else v)' "$1" "$2" 2>/dev/null; }

# vnc_scenario NAME ITEM [PASSWORD] [MEASURE]
vnc_scenario() {
    local name="$1" item="$2" password="${3:-}" measure="${4:-}" port ready_s notes summary pw=()
    [ -n "$password" ] && pw=(--password "$password")
    start_scenario "$name"
    if ! wait_ready "$name" 600; then
        notes=$(kernel_notes "gui-$name")
        record gui "$item" "$(kill -0 "$GPID" 2>/dev/null && echo hang || echo fails)" \
            "not ready after $(awk -v a="$GSTART" -v b="$(date +%s.%N)" 'BEGIN{printf "%.0f", b-a}') s; guest: $(guest_log_tail "$name" 6)${notes:+ [kernel: $notes]}"
        stop_scenario "$name"
        return
    fi
    ready_s=$(awk -v a="$GSTART" -v b="$(date +%s.%N)" 'BEGIN{printf "%.1f", b-a}')
    port=$(cat "$G/$name.ready")
    if [ "$port" = none ]; then
        stop_scenario "$name"
        notes=$(kernel_notes "gui-$name")
        if grep -q 'RESULT .* running after' "$G/$name.guest.log" 2>/dev/null; then
            record gui "$item" works "ready in ${ready_s}s; $(grep RESULT "$LOGS/gui-$name.guest.log" | tr '\n' ' ')${notes:+ [kernel: $notes]}"
        else
            record gui "$item" fails "$(guest_log_tail "$name" 6)${notes:+ [kernel: $notes]}"
        fi
        return
    fi
    timeout 200 python3 -I "$REPO/tests/gui/rfb.py" capture 127.0.0.1 "$port" "$FRAMES/$name.png" "${pw[@]}" \
        --timeout 150 --json "$OUT/$name-capture.json" >"$LOGS/gui-$name.capture" 2>&1
    summary=$(python3 -I -c '
import json,sys
d=json.load(open(sys.argv[1]))
if "error" in d: print("capture error: "+d["error"]); sys.exit()
print("%sx%s %s, security %s, %d colours, %.1f%% non-background, magenta box %s, first frame %.1fs" % (d["width"], d["height"], "non-blank" if d["non_blank"] else "BLANK", d["security"], d["distinct_colours"], 100*d["non_background_share"], d["magenta_bbox"], d["first_frame_s"] or -1))
' "$OUT/$name-capture.json" 2>/dev/null || tail -n 2 "$LOGS/gui-$name.capture" | tr '\n' ' ')
    if [ -n "$measure" ] && [ "$(json_get "$OUT/$name-capture.json" non_blank)" = True ]; then
        local box c0 c1 t0 t1
        box=$(python3 -I -c 'import json,sys; b=json.load(open(sys.argv[1]))["magenta_bbox"]; print(",".join(map(str,b)) if b else "")' "$OUT/$name-capture.json")
        c0=$(cpu_seconds "$GPID"); t0=$(date +%s.%N)
        timeout 300 python3 -I "$REPO/tests/gui/rfb.py" measure 127.0.0.1 "$port" "${pw[@]}" --seconds 20 --keys 10 \
            ${box:+--region "$box"} --json "$OUT/$name-measure.json" >"$LOGS/gui-$name.measure" 2>&1
        c1=$(cpu_seconds "$GPID"); t1=$(date +%s.%N)
        python3 -I -c '
import json,sys
d=json.load(open(sys.argv[1])); d["emulator_cpu_share"]=round((float(sys.argv[3])-float(sys.argv[2]))/(float(sys.argv[5])-float(sys.argv[4])),3)
json.dump(d,open(sys.argv[1],"w"))' "$OUT/$name-measure.json" "$c0" "$c1" "$t0" "$t1" 2>/dev/null
        record measure "$item" works "$(cat "$OUT/$name-measure.json" 2>/dev/null | cut -c1-380)"
    fi
    # Idle CPU over 10 s with the clients running.
    local i0 i1
    i0=$(cpu_seconds "$GPID"); sleep 10; i1=$(cpu_seconds "$GPID")
    stop_scenario "$name"
    notes=$(kernel_notes "gui-$name")
    if [ "$(json_get "$OUT/$name-capture.json" non_blank)" = True ]; then
        record gui "$item" works "ready in ${ready_s}s; $summary; idle CPU $(awk -v a="$i0" -v b="$i1" 'BEGIN{printf "%.0f%%", (b-a)*10}') of one core${notes:+ [kernel: $notes]}"
    else
        record gui "$item" fails "ready in ${ready_s}s; $summary; guest: $(guest_log_tail "$name" 5)${notes:+ [kernel: $notes]}"
    fi
}

servers() {
    vnc_scenario xvnc "TigerVNC Xvnc + xterm, xclock, xeyes" "" measure
    vnc_scenario xvnc-auth "Xvnc with VNC password authentication" termios1
    vnc_scenario xvfb-x11vnc "Xvfb + x11vnc (MIT-SHM)" "" measure
    vnc_scenario xvfb-x11vnc-noshm "Xvfb + x11vnc -noshm" ""
    vnc_scenario weston "weston headless + weston-simple-shm (wl_shm)" ""
    vnc_scenario sway-wayvnc "sway headless (pixman) + foot + wayvnc" ""
    vnc_scenario cage-wayvnc "cage headless (pixman) + foot + wayvnc" ""
    vnc_scenario toolkits "Tk, GTK (zenity), glxgears on Xvnc" ""
    for t in "tk wish" "gtk zenity"; do
        if grep -q "RESULT $t running" "$LOGS/gui-toolkits.guest.log" 2>/dev/null; then
            record gui "toolkit: $t" works "$(grep "RESULT $t" "$LOGS/gui-toolkits.guest.log")"
        else
            record gui "toolkit: $t" fails "$(grep -A3 "RESULT $t\|started ${t#* }" "$LOGS/gui-toolkits.guest.log" 2>/dev/null | tr '\n' ' ' | cut -c1-300)"
        fi
    done
    if grep -q 'frames in' "$LOGS/gui-toolkits.guest.log" 2>/dev/null; then
        record gui "glxgears (Mesa, LIBGL_ALWAYS_SOFTWARE)" works "$(grep -E 'GL_RENDERER|frames in' "$LOGS/gui-toolkits.guest.log" | tr '\n' ' ' | cut -c1-300)"
    else
        record gui "glxgears (Mesa, LIBGL_ALWAYS_SOFTWARE)" fails "$(grep -iE 'glx|gl_|mesa|error' "$LOGS/gui-toolkits.guest.log" 2>/dev/null | tail -n 4 | tr '\n' ' ' | cut -c1-300)"
    fi
}

# Headless Chromium from Debian packages in a native chroot on the runner.
chromium_root() {
    local root="$OUT/chromium-root"
    if [ ! -x "$root/usr/bin/chromium" ]; then
        bash "$REPO/tests/distro/make-debian-rootfs.sh" "$root" "$OUT/chromium-root-manifest.txt" >"$LOGS/chromium-debootstrap.out" 2>&1 || return 1
        sudo chroot "$root" apt-get update >>"$LOGS/chromium-debootstrap.out" 2>&1
        sudo chroot "$root" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends chromium fonts-dejavu-core \
            >>"$LOGS/chromium-debootstrap.out" 2>&1 || return 1
    fi
    sudo mountpoint -q "$root/proc" || sudo mount -t proc proc "$root/proc"
    sudo mountpoint -q "$root/dev" || sudo mount --bind /dev "$root/dev"
    sudo mountpoint -q "$root/dev/shm" || sudo mount -t tmpfs tmpfs "$root/dev/shm"
    sudo mkdir -p "$root/out"
    sudo mountpoint -q "$root/out" || sudo mount --bind "$OUT" "$root/out"
    CHROOT="$root"
}

chromium_shot() { # chromium_shot NAME URL
    local name="$1" url="$2"
    sudo chroot "$CHROOT" chromium --headless=new --no-sandbox --disable-gpu --hide-scrollbars \
        --remote-debugging-port=9222 --user-data-dir=/tmp/chromium-profile --window-size=1100,860 about:blank \
        >"$LOGS/chromium-$name.out" 2>&1 &
    local cpid=$! i=0
    while ! curl -fs http://127.0.0.1:9222/json/version >/dev/null 2>&1 && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
    timeout 240 python3 -I "$REPO/tests/gui/cdp.py" 9222 "$url" "$FRAMES/$name.png" --wait 120 --sample 10 \
        --json "$OUT/$name-viewer.json" >"$LOGS/gui-$name.cdp" 2>&1
    local rc=$?
    sudo pkill -f remote-debugging-port=9222 2>/dev/null
    wait "$cpid" 2>/dev/null
    return $rc
}

viewer() {
    if ! chromium_root; then
        record viewer "headless Chromium (Debian package)" fails "$(tail -n 3 "$LOGS/chromium-debootstrap.out" | tr '\n' ' ')"
        return
    fi
    record viewer "headless Chromium (Debian package)" works "$(sudo chroot "$CHROOT" chromium --version 2>/dev/null)"
    start_scenario novnc
    if ! wait_ready novnc 600; then
        record viewer "noVNC via websockify" "$(kill -0 "$GPID" 2>/dev/null && echo hang || echo fails)" "guest: $(guest_log_tail novnc 6)"
        stop_scenario novnc
        return
    fi
    local url="http://127.0.0.1:6080/vnc.html?autoconnect=1&resize=scale&reconnect=1"
    local c0 t0 c1 t1
    c0=$(cpu_seconds "$GPID"); t0=$(date +%s.%N)
    if chromium_shot novnc-chromium "$url"; then
        c1=$(cpu_seconds "$GPID"); t1=$(date +%s.%N)
        record viewer "noVNC via websockify in Chromium" works "$(cat "$OUT/novnc-chromium-viewer.json" | cut -c1-300); emulator CPU $(awk -v a="$c0" -v b="$c1" -v s="$t0" -v e="$t1" 'BEGIN{printf "%.0f%%", 100*(b-a)/(e-s)}') of one core while viewing"
    else
        record viewer "noVNC via websockify in Chromium" fails "$(cat "$OUT/novnc-chromium-viewer.json" 2>/dev/null | cut -c1-300) guest: $(guest_log_tail novnc 4)"
    fi
    stop_scenario novnc
}

tool() {
    start_scenario tool
    if ! wait_ready tool 600; then
        record tool "termios-gui start/run" "$(kill -0 "$GPID" 2>/dev/null && echo hang || echo fails)" "guest: $(guest_log_tail tool 8)"
        stop_scenario tool
        return
    fi
    local port url password
    port=$(cat "$G/tool.ready")
    url=$(cat "$G/tool.url" 2>/dev/null)
    password=$(printf '%s' "$url" | sed -n 's/.*[?&]password=\([^&]*\).*/\1/p')
    record tool "termios-gui url" "$([ -n "$url" ] && echo works || echo fails)" "$(printf '%s' "$url" | sed 's/password=[^&]*/password=.../')"
    timeout 200 python3 -I "$REPO/tests/gui/rfb.py" capture 127.0.0.1 "$port" "$FRAMES/tool.png" ${password:+--password "$password"} \
        --timeout 150 --json "$OUT/tool-capture.json" >"$LOGS/gui-tool.capture" 2>&1
    if [ "$(json_get "$OUT/tool-capture.json" non_blank)" = True ]; then
        record tool "termios-gui start + run xterm, VNC frame" works "$(cut -c1-300 "$OUT/tool-capture.json")"
    else
        record tool "termios-gui start + run xterm, VNC frame" fails "$(cut -c1-300 "$OUT/tool-capture.json" 2>/dev/null) $(guest_log_tail tool 6)"
    fi
    if [ -n "${CHROOT:-}" ] || chromium_root; then
        if chromium_shot tool-chromium "$url"; then
            record tool "termios-gui url in Chromium" works "$(cut -c1-300 "$OUT/tool-chromium-viewer.json")"
        else
            record tool "termios-gui url in Chromium" fails "$(cut -c1-300 "$OUT/tool-chromium-viewer.json" 2>/dev/null)"
        fi
    fi
    stop_scenario tool
    for what in "paste ok" "copy ok: from-x-selection" "termios-gui stop ok"; do
        if grep -q "$what" "$LOGS/gui-tool.guest.log"; then
            record tool "termios-gui ${what%% ok*}" works "$(grep -m1 "$what\|X clipboard now" "$LOGS/gui-tool.guest.log" | cut -c1-200)"
        else
            record tool "termios-gui ${what%% ok*}" fails "$(guest_log_tail tool 6)"
        fi
    done
}

case "${1:-}" in
prepare) prepare ;;
probes) probes ;;
servers) servers ;;
viewer) viewer ;;
tool) tool ;;
*) echo "usage: $0 prepare|probes|servers|viewer|tool" >&2; exit 2 ;;
esac
exit 0
