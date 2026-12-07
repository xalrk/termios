#!/bin/sh
# Termios-managed: the Termux:API compatibility commands. Termios installs this
# file at /usr/local/share/termios/termux-compat.sh, and a small termux-NAME
# script in /usr/local/bin for each command that runs it as
# "termux-compat.sh NAME ARGUMENTS...". Each command translates the Termux
# command line and output format to a termios subcommand; what iOS cannot
# provide is left out or null, never invented. See docs/TERMUX_COMPAT.md.

name=$1
[ $# -gt 0 ] && shift
me=termux-$name

die() { echo "$me: $*" >&2; exit 1; }
# Termux's own commands exit 1 on a usage error; so do these.
usage() { echo "usage: $me $*" >&2; exit 1; }
# Options iOS has no equivalent for are accepted, with this note.
ignored() { echo "$me: $1 is not supported on iOS and is ignored" >&2; }
impossible() { echo "$me: not possible on iOS: $*" >&2; exit 1; }
# Possible on iOS, but Termios does not offer it.
not_provided() { echo "$me: not provided in Termios: $*" >&2; exit 1; }

# A JSON string literal. Control characters (ESC among them) are written as
# \uXXXX escapes, so they never reach a terminal raw and a name read back from
# the JSON is the same name.
json() {
    printf '"'
    printf '%s\n' "$1" | awk '
    BEGIN {
        for (i = 1; i < 32; i++) code[sprintf("%c", i)] = sprintf("\\u%04x", i)
        code[sprintf("%c", 127)] = "\\u007f"
        code["\t"] = "\\t"; code["\\"] = "\\\\"; code["\""] = "\\\""
    }
    NR > 1 { printf "%s", "\\n" }
    {
        out = ""
        for (i = 1; i <= length($0); i++) {
            c = substr($0, i, 1)
            if (c in code) c = code[c]
            out = out c
        }
        printf "%s", out
    }'
    printf '"'
}

# The value of "KEY": in a one-line JSON object on stdin: a string (unquoted),
# number, boolean, null, flat array or flat object.
value() {
    sed -n -E "s/.*\"$1\":(\"[^\"]*\"|\\[[^]]*\\]|\\{[^}]*\\}|[^,}]*).*/\\1/p" | head -n 1 | sed 's/^"\(.*\)"$/\1/'
}

# The string value of the last "text" key in a one-line JSON object on stdin,
# with the common escapes undone; termios listen puts the whole transcript
# last, after its segments.
json_text() {
    sed -n -E 's/.*"text":"(([^"\\]|\\.)*)".*/\1/p' |
        sed -e 's/\\"/"/g' -e 's/\\\//\//g' -e 's/\\n/ /g' -e 's/\\t/ /g' -e 's/\\\\/\\/g' | head -n 1
}

# Text from the arguments, or from stdin when there are none.
text_or_stdin() {
    if [ $# -gt 0 ]; then printf '%s' "$*"; else cat; fi
}

# A date (YYYY-MM-DD, at midnight) in the format Termux gives: Java's
# Date.toString(), or a SimpleDateFormat PATTERN with y, M, d, E, H, h, m, s,
# S, a, z and Z letters and 'quoted' text; other letters are kept as they are.
java_date() {
    zone=$(date +%Z) offset=$(date +%z)
    [ -n "$2" ] || set -- "$1" "EEE MMM dd HH:mm:ss zzz yyyy"
    printf '%s\n' "$2" | awk -v ymd="$1" -v zone="$zone" -v offset="$offset" '
    function pad(n, w) { return sprintf("%0" w "d", n) }
    {
        split(ymd, part, "-"); y = part[1] + 0; m = part[2] + 0; d = part[3] + 0
        split("January February March April May June July August September October November December", months, " ")
        split("Sunday Monday Tuesday Wednesday Thursday Friday Saturday", days, " ")
        # Day of the week (Sakamoto), 0 = Sunday.
        split("0 3 2 5 0 3 5 1 4 6 2 4", t, " ")
        yy = m < 3 ? y - 1 : y
        wd = (yy + int(yy / 4) - int(yy / 100) + int(yy / 400) + t[m] + d) % 7
        p = $0; out = ""; i = 1; n = length(p)
        while (i <= n) {
            c = substr(p, i, 1)
            if (c == "\047") {
                if (substr(p, i + 1, 1) == "\047") { out = out "\047"; i += 2; continue }
                j = index(substr(p, i + 1), "\047")
                if (j == 0) { out = out substr(p, i + 1); break }
                out = out substr(p, i + 1, j - 1); i += j + 1; continue
            }
            k = i
            while (k <= n && substr(p, k, 1) == c) k++
            w = k - i
            if (c == "y") out = out (w == 2 ? pad(y % 100, 2) : pad(y, w))
            else if (c == "M") out = out (w >= 4 ? months[m] : w == 3 ? substr(months[m], 1, 3) : pad(m, w))
            else if (c == "d") out = out pad(d, w)
            else if (c == "E") out = out (w >= 4 ? days[wd + 1] : substr(days[wd + 1], 1, 3))
            else if (c == "H" || c == "m" || c == "s" || c == "S") out = out pad(0, w)
            else if (c == "h") out = out pad(12, w)
            else if (c == "a") out = out "AM"
            else if (c == "z") out = out zone
            else if (c == "Z") out = out offset
            else out = out substr(p, i, w)
            i = k
        }
        print out
    }'
}

# termios notify takes ids of letters, digits, '.', '_' and '-'; Termux takes
# any text, so other characters become '_' (the same way for posting and
# removing).
notify_id() {
    printf '%s' "$1" | tr -c 'A-Za-z0-9._-' '_'
}

# Whether termios notify has ids and removal (version 2), asked once per
# process from the features map of termios info.
notify_features=unknown
notify_v2() {
    if [ "$notify_features" = unknown ]; then
        notify_features=$(termios info 2>/dev/null | sed -n 's/.*"notify":\[\([^]]*\)\].*/\1/p')
    fi
    case $notify_features in *'"--id"'*'"--remove"'*|*'"--remove"'*'"--id"'*) return 0 ;; esac
    return 1
}

case $name in

notification)
    title='' content='' id='' sound='' group='' priority='' ongoing='' buttons=0
    b1='' b2='' b3='' a1='' a2='' a3=''
    while [ $# -gt 0 ]; do
        case $1 in
        -t|--title) title=$2; shift ;;
        -c|--content) content=$2; shift ;;
        -i|--id) id=$2; shift ;;
        --group) group=$2; shift ;;
        --priority) priority=$2; shift ;;
        --button1) b1=$2; buttons=1; shift ;;
        --button2) b2=$2; buttons=1; shift ;;
        --button3) b3=$2; buttons=1; shift ;;
        --button1-action) a1=$2; shift ;;
        --button2-action) a2=$2; shift ;;
        --button3-action) a3=$2; shift ;;
        --image-path|--type|--led-color|--led-on|--led-off|--vibrate|--icon|--channel|--action|--on-delete|\
        --media-next|--media-pause|--media-play|--media-previous)
            ignored "$1"; shift ;;
        --sound) sound=1 ;;
        --ongoing) ongoing=1 ;;
        --alert-once) ignored "$1" ;;
        -h|--help) usage "[-t TITLE] [-c CONTENT] [-i ID] [--group G] [--priority P] [--sound] [--buttonN TEXT --buttonN-action ACTION]" ;;
        *) die "unknown option $1" ;;
        esac
        shift
    done
    [ -n "$content" ] || content=$(cat)
    [ -n "$content" ] || content=" "
    if notify_v2; then
        # termios notify version 2: ids, groups, levels, sound, removal and
        # questions with options.
        set -- --sound "$([ -n "$sound" ] && echo default || echo none)"
        [ -n "$title" ] && set -- "$@" -t "$title"
        [ -n "$id" ] && set -- "$@" --id "$(notify_id "$id")"
        [ -n "$group" ] && set -- "$@" --group "$group"
        case $priority in min|low) set -- "$@" --level passive ;; esac
        [ -n "$ongoing" ] && ignored "--ongoing (iOS has no pinned notifications)"
        if [ "$buttons" = 1 ]; then
            # Buttons become a question with options; a waiter in the
            # background runs the chosen button's action, as Termux would.
            # termios notify (version 2) takes -t, --id, --group, --sound and
            # --level together with --ask and --option; --wait 0 waits
            # without a limit (the app bounds it at 12 hours), and without
            # --json the chosen option's label is printed on its own line.
            for label in "$b1" "$b2" "$b3"; do
                [ -n "$label" ] && set -- "$@" --option "$label"
            done
            (
                answer=$(termios notify --ask "$content" "$@" --wait 0) || exit 0
                case $answer in
                "$b1") [ -n "$a1" ] && sh -c "$a1" ;;
                "$b2") [ -n "$a2" ] && sh -c "$a2" ;;
                "$b3") [ -n "$a3" ] && sh -c "$a3" ;;
                esac
            ) > /dev/null 2>&1 < /dev/null &
            exit 0
        fi
        termios notify "$@" -- "$content" > /dev/null
    else
        [ "$buttons" = 1 ] && ignored "notification buttons (this Termios version has no notification actions)"
        [ -n "$id" ] && ignored "-i (this Termios version cannot replace or remove notifications by id)"
        if [ -n "$title" ]; then
            termios notify -t "$title" -- "$content" > /dev/null
        else
            termios notify -- "$content" > /dev/null
        fi
    fi ;;

notification-remove)
    [ $# -eq 1 ] || usage "notification-id"
    notify_v2 || impossible "this Termios version cannot remove a notification by id"
    exec termios notify --remove "$(notify_id "$1")" ;;

toast)
    # The least intrusive equivalent: a line on the terminal, which is where
    # the user is looking when a program in it shows a toast.
    while [ $# -gt 0 ]; do
        case $1 in
        -s) ignored "$1" ;;
        -b|-c|-g) ignored "$1"; shift ;;
        -h) usage "[-s] [-b COLOR] [-c COLOR] [-g top|middle|bottom] [TEXT]" ;;
        *) break ;;
        esac
        shift
    done
    message=$(text_or_stdin "$@")
    printf '%s\n' "$message" >&2 ;;

open)
    mode=view
    while [ $# -gt 0 ]; do
        case $1 in
        --send) mode=send ;;
        --view) mode=view ;;
        --chooser) ignored "$1" ;;
        --content-type) ignored "$1"; shift ;;
        -h) usage "[--send | --view] [--chooser] [--content-type TYPE] PATH-OR-URL" ;;
        --) shift; break ;;
        *) break ;;
        esac
        shift
    done
    [ $# -eq 1 ] || usage "[--send | --view] [--chooser] [--content-type TYPE] PATH-OR-URL"
    case $1 in
    *://*|mailto:*|tel:*|sms:*) exec termios open -a -- "$1" ;;
    esac
    [ -e "$1" ] || die "$1: no such file"
    if [ "$mode" = send ]; then exec termios share -- "$1"; fi
    exec termios open-in -- "$1" ;;

open-url)
    [ $# -eq 1 ] || usage "URL"
    exec termios open -- "$1" ;;

share)
    title='' action=view
    while [ $# -gt 0 ]; do
        case $1 in
        -a) action=$2; shift ;;
        -c) ignored "$1"; shift ;;
        -d) ignored "$1" ;;
        -t) title=$2; shift ;;
        -h) usage "[-a edit|send|view] [-c TYPE] [-d] [-t TITLE] [FILE]" ;;
        *) break ;;
        esac
        shift
    done
    # Termux's default action is view: a file opens in another app; text
    # from stdin can only be shared.
    case $action in
    view|edit) if [ $# -eq 1 ]; then exec termios open-in -- "$1"; fi ;;
    send) ;;
    *) die "Unsupported action: '$action'" ;;
    esac
    if [ -n "$title" ]; then exec termios share -t "$title" -- "$@"; fi
    exec termios share -- "$@" ;;

dialog)
    widget=text title='' hint='' values='' range='' date_format=''
    case $1 in
    -l)
        cat <<'EOF'
confirm - Show confirmation dialog
checkbox - Select multiple values using checkboxes
counter - Pick a number in specified range
date - Pick a date
radio - Pick a single value from radio buttons
sheet - Pick a value from sliding bottom sheet
speech - Obtain speech using device microphone
spinner - Pick a single value from a dropdown spinner
text - Input text (default)
time - Pick a time value
EOF
        exit 0 ;;
    confirm|checkbox|counter|date|radio|sheet|spinner|speech|text|time) widget=$1; shift ;;
    esac
    while [ $# -gt 0 ]; do
        case $1 in
        -t) title=$2; shift ;;
        -i) hint=$2; shift ;;
        -v) values=$2; shift ;;
        -m|-n|-p) ignored "$1" ;;
        -r) range=$2; shift ;;
        -d) date_format=$2; shift ;;
        *) die "unknown option $1" ;;
        esac
        shift
    done
    question=${title:-$hint}
    [ -n "$question" ] || question="Input"
    # The result of a dialog that was not answered with OK; Cancel (status 1)
    # is an answer, as in Termux, other statuses are passed on.
    cancelled() {
        echo '{"code":-2,"text":""}'
        [ "$1" -eq 1 ] || exit "$1"
    }
    case $widget in
    confirm)
        termios dialog confirm -- "$question${hint:+ ($hint)}"
        status=$?
        case $status in
        0) echo '{"code":-1,"text":"yes"}' ;;
        1) echo '{"code":-2,"text":"no"}' ;;
        *) echo '{"code":-2,"text":""}'; exit "$status" ;;
        esac ;;
    text)
        if answer=$(termios dialog input -- "$question"); then
            printf '{"code":-1,"text":%s}\n' "$(json "$answer")"
        else
            cancelled $?
        fi ;;
    radio|sheet|spinner)
        [ -n "$values" ] || usage "$widget -v VALUE,VALUE..."
        old_ifs=$IFS
        IFS=,
        # shellcheck disable=SC2086
        set -- $values
        IFS=$old_ifs
        if answer=$(termios dialog choose -- "$question" "$@"); then
            index=0
            for option in "$@"; do
                [ "$option" = "$answer" ] && break
                index=$((index + 1))
            done
            printf '{"code":-1,"text":%s,"index":%d}\n' "$(json "$answer")" "$index"
        else
            cancelled $?
        fi ;;
    checkbox)
        [ -n "$values" ] || usage "$widget -v VALUE,VALUE..."
        old_ifs=$IFS
        IFS=,
        # shellcheck disable=SC2086
        set -- $values
        IFS=$old_ifs
        if answer=$(termios dialog checkbox -- "$question" "$@"); then
            # The chosen options arrive in order, one per line: each is
            # matched to the next option with that text.
            text='' list='' index=0
            for option in "$@"; do
                first=$(printf '%s\n' "$answer" | head -n 1)
                if [ -n "$answer" ] && [ "$option" = "$first" ]; then
                    text="$text${text:+, }$option"
                    list="$list${list:+,}{\"index\":$index,\"text\":$(json "$option")}"
                    answer=$(printf '%s\n' "$answer" | sed 1d)
                fi
                index=$((index + 1))
            done
            if [ -n "$list" ]; then
                printf '{"code":-1,"text":%s,"values":[%s]}\n' "$(json "[$text]")" "$list"
            else
                echo '{"code":-1,"text":"[]"}'
            fi
        else
            cancelled $?
        fi ;;
    counter)
        # Termux: -r MIN,MAX,START (default 0,100,50).
        set --
        if [ -n "$range" ]; then
            old_ifs=$IFS
            IFS=,
            # shellcheck disable=SC2086
            set -- $range
            IFS=$old_ifs
            [ $# -eq 3 ] || usage "counter [-r MIN,MAX,START]"
            set -- -r "$1,$2" -d "$3"
        fi
        if answer=$(termios dialog counter "$@" -- "$question"); then
            printf '{"code":-1,"text":%s}\n' "$(json "$answer")"
        else
            cancelled $?
        fi ;;
    time)
        if answer=$(termios dialog time -- "$question"); then
            printf '{"code":-1,"text":%s}\n' "$(json "$answer")"
        else
            cancelled $?
        fi ;;
    date)
        if answer=$(termios dialog date -- "$question"); then
            printf '{"code":-1,"text":%s}\n' "$(json "$(java_date "$answer" "$date_format")")"
        else
            cancelled $?
        fi ;;
    speech)
        # termios listen, with its own "recording" alert and Stop button.
        if answer=$(termios listen); then
            printf '{"code":-1,"text":%s}\n' "$(json "$(printf '%s\n' "$answer" | json_text)")"
        else
            cancelled $?
        fi ;;
    *)
        echo "$me: the $widget widget is not available in Termios" >&2
        exit 1 ;;
    esac ;;

battery-status)
    [ $# -eq 0 ] || usage ""
    info=$(termios info) || exit $?
    level=$(echo "$info" | value battery_level)
    state=$(echo "$info" | value battery_state)
    # Like Termux, fields without a value are left out: iOS reports no
    # health, temperature, voltage or current, and not how power arrives.
    plugged=''
    case $state in
    charging) status=CHARGING ;;
    full) status=FULL ;;
    unplugged) status=DISCHARGING plugged=',"plugged":"UNPLUGGED"' ;;
    *) status=UNKNOWN ;;
    esac
    percentage=''
    case $level in
    ''|null|-*) ;;
    *) percentage=$(awk -v l="$level" 'BEGIN { printf ",\"percentage\":%d", l * 100 + 0.5 }') ;;
    esac
    printf '{"status":"%s"%s%s}\n' "$status" "$plugged" "$percentage" ;;

brightness)
    [ $# -eq 1 ] || usage "auto | 0-255"
    case $1 in
    auto) die "automatic brightness can only be changed in Settings" ;;
    *[!0-9]*|'') usage "auto | 0-255" ;;
    esac
    [ "$1" -le 255 ] || usage "auto | 0-255"
    exec termios brightness "$(awk -v b="$1" 'BEGIN { printf "%.3f", b / 255 }')" ;;

vibrate)
    duration=1000
    while [ $# -gt 0 ]; do
        case $1 in
        -d) duration=$2; shift ;;
        -f) ;;
        *) usage "[-d MS] [-f]" ;;
        esac
        shift
    done
    # termios haptic takes 1 to 5000 ms; -f (vibrate in silent mode) is how
    # iOS haptics always play.
    case $duration in
    ''|*[!0-9]*) usage "[-d MS] [-f]" ;;
    esac
    duration=$(awk -v d="$duration" 'BEGIN { d += 0; if (d < 1) d = 1; if (d > 5000) d = 5000; printf "%d", d }')
    exec termios haptic -d "$duration" heavy ;;

torch)
    case $1 in
    on|off) exec termios torch "$1" ;;
    *) usage "on | off" ;;
    esac ;;

tts-engines)
    echo '[{"name":"AVSpeechSynthesizer","label":"iOS speech synthesis","default":true}]' ;;

tts-speak)
    language='' region='' rate=1 pitch=1
    while [ $# -gt 0 ]; do
        case $1 in
        -e|-v|-s) ignored "$1"; shift ;;
        -p) pitch=$2; shift ;;
        -l) language=$2; shift ;;
        -n) region=$2; shift ;;
        -r) rate=$2; shift ;;
        *) break ;;
        esac
        shift
    done
    # Termux's rate is a factor around 1.0; termios takes 0 to 1 with 0.5
    # as the normal speed.
    speed=$(awk -v r="$rate" 'BEGIN { s = r * 0.5; if (s < 0) s = 0; if (s > 1) s = 1; printf "%.2f", s }')
    # Both take the pitch as a factor of the normal one; iOS from 0.5 to 2.
    pitch=$(awk -v p="$pitch" 'BEGIN { p += 0; if (p < 0.5) p = 0.5; if (p > 2) p = 2; printf "%.2f", p }')
    message=$(text_or_stdin "$@")
    if [ -n "$language" ]; then
        exec termios say -r "$speed" -p "$pitch" -l "$language${region:+-$region}" -- "$message"
    fi
    exec termios say -r "$speed" -p "$pitch" -- "$message" ;;

speech-to-text)
    [ $# -eq 0 ] || usage ""
    # As Termux prints them: each partial result, then the final text, one
    # per line.
    status_file=$(mktemp "${TMPDIR:-/tmp}/termux-speech.XXXXXX") || exit 1
    trap 'rm -f "$status_file"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    { termios listen --partial; echo $? > "$status_file"; } | while IFS= read -r line; do
        printf '%s\n' "$line" | json_text
    done
    status=$(cat "$status_file")
    rm -f "$status_file"
    exit "${status:-1}" ;;

location)
    request=once
    while [ $# -gt 0 ]; do
        case $1 in
        -p) ignored "$1"; shift ;;
        -r) request=$2; shift ;;
        *) usage "[-p gps|network|passive] [-r once|last|updates]" ;;
        esac
        shift
    done
    # One termios location object in Termux's form: bearing is the course,
    # elapsedMs the age of the position; iOS does not name a provider.
    field() {  # OBJECT KEY: the value, or null
        found=$(printf '%s\n' "$1" | value "$2")
        printf '%s' "${found:-null}"
    }
    report() {
        age=$(field "$1" age)
        case $age in
        null) elapsed=null ;;
        *) elapsed=$(awk -v a="$age" 'BEGIN { printf "%d", a * 1000 + 0.5 }') ;;
        esac
        printf '{"latitude":%s,"longitude":%s,"altitude":%s,"accuracy":%s,"vertical_accuracy":%s,' \
            "$(field "$1" latitude)" "$(field "$1" longitude)" "$(field "$1" altitude)" \
            "$(field "$1" accuracy)" "$(field "$1" vertical_accuracy)"
        printf '"bearing":%s,"speed":%s,"elapsedMs":%s,"provider":null}\n' \
            "$(field "$1" course)" "$(field "$1" speed)" "$elapsed"
    }
    case $request in
    once) position=$(termios location) || exit $? ;;
    last) position=$(termios location --last) || exit $? ;;
    updates)
        termios location --watch | while IFS= read -r position; do report "$position"; done
        exit 0 ;;
    *) usage "[-p gps|network|passive] [-r once|last|updates]" ;;
    esac
    report "$position" ;;

sensor)
    list='' sensors='' count=0 delay=1000 all=''
    while [ $# -gt 0 ]; do
        case $1 in
        -l) list=1 ;;
        -a) all=1 ;;
        -s) sensors=$2; shift ;;
        -n) count=$2; shift ;;
        -d) delay=$2; shift ;;
        -c) exit 0 ;;
        *) usage "-l | -a | -s NAME[,NAME] [-n COUNT] [-d MS] | -c" ;;
        esac
        shift
    done
    names='Accelerometer Gravity Gyroscope Magnetic_Field Pressure Proximity'
    if [ -n "$list" ]; then
        echo '{"sensors":["Accelerometer","Gravity","Gyroscope","Magnetic Field","Pressure","Proximity"]}'
        exit 0
    fi
    [ -n "$all" ] || [ -n "$sensors" ] || usage "-l | -a | -s NAME[,NAME] [-n COUNT] [-d MS] | -c"
    wanted=$(printf '%s' "${sensors:-$names}" | tr ',' '\n' | tr ' ' '\n' | tr '[:upper:]' '[:lower:]' | tr '_' ' ')
    pressure=''
    case $wanted in *pressure*) pressure=-p ;; esac
    triple() {  # KEY from the reading: [x,y,z] scaled by $2
        object=$(echo "$reading" | value "$1")
        [ -n "$object" ] || { printf 'null'; return; }
        echo "$object" | awk -v scale="$2" '{
            gsub(/[{}"]/, ""); n = split($0, parts, ",")
            for (i = 1; i <= n; i++) { split(parts[i], kv, ":"); v[kv[1]] = kv[2] * scale }
            printf "[%s,%s,%s]", v["x"], v["y"], v["z"] }'
    }
    taken=0
    # Like Termux: continuous until interrupted unless -n gives a count.
    while [ "$count" -eq 0 ] || [ "$taken" -lt "$count" ]; do
        # shellcheck disable=SC2086
        reading=$(termios sensor $pressure) || exit $?
        out='' separator=''
        add() {  # NAME VALUES
            case $wanted in *"$(echo "$1" | tr '[:upper:]' '[:lower:]')"*) ;; *) return ;; esac
            [ "$2" = null ] && return
            out="$out$separator\"$1\":{\"values\":$2}"
            separator=,
        }
        # iOS reports g; Termux reports m/s^2 and degrees are radians in both.
        gravity=$(triple gravity 9.80665)
        user=$(triple user_acceleration 9.80665)
        if [ "$gravity" != null ] && [ "$user" != null ]; then
            accelerometer=$(printf '%s %s' "$gravity" "$user" | tr -d '[]' | tr ',' ' ' |
                awk '{ printf "[%s,%s,%s]", $1 + $4, $2 + $5, $3 + $6 }')
        else
            accelerometer=null
        fi
        add Accelerometer "$accelerometer"
        add Gravity "$gravity"
        add Gyroscope "$(triple rotation_rate 1)"
        add "Magnetic Field" "$(triple magnetic_field 1)"
        kpa=$(echo "$reading" | value pressure_kpa)
        [ -n "$kpa" ] && add Pressure "[$(awk -v p="$kpa" 'BEGIN { printf "%s", p * 10 }')]"
        proximity=$(echo "$reading" | value proximity)
        case $proximity in true) add Proximity "[0]" ;; false) add Proximity "[5]" ;; esac
        echo "{$out}"
        taken=$((taken + 1))
        if [ "$count" -eq 0 ] || [ "$taken" -lt "$count" ]; then
            sleep "$(awk -v d="$delay" 'BEGIN { printf "%.3f", d / 1000 }')"
        fi
    done ;;

camera-info)
    [ $# -eq 0 ] || usage ""
    # Termux's usual ids: 0 the back camera, 1 the front one, the two that
    # termux-camera-photo -c can open. Android's details (output sizes,
    # focal lengths and the like) are not reported.
    cameras=$(termios camera --list) || exit 1
    out=''
    case $cameras in *'"position":"back"'*) out='{"id":"0","facing":"back"}' ;; esac
    case $cameras in *'"position":"front"'*) out="${out:+$out,}"'{"id":"1","facing":"front"}' ;; esac
    echo "[$out]" ;;

camera-photo)
    front=''
    while [ $# -gt 0 ]; do
        case $1 in
        -c) case $2 in
            0) front='' ;;
            1) front=1 ;;
            *) ignored "-c $2 (0 is the back camera, 1 the front one)" ;;
            esac
            shift ;;
        *) break ;;
        esac
        shift
    done
    [ $# -eq 1 ] || usage "[-c CAMERA-ID] OUTPUT-FILE"
    # termios camera writes JPEG, as Termux does, except PNG for a name
    # ending in .png.
    if [ -n "$front" ]; then
        termios camera -f -- "$1" > /dev/null
    else
        termios camera -- "$1" > /dev/null
    fi ;;

microphone-record)
    file='' limit=''
    while [ $# -gt 0 ]; do
        case $1 in
        -f) file=$2; shift ;;
        -l) limit=$2; shift ;;
        -d) ;;  # Termux: record with the defaults, as here
        -e|-b|-r|-c) ignored "$1"; shift ;;
        -i) echo '{"isRecording":false}'; exit 0 ;;
        -q) die "-q is not supported: recording runs in the foreground until its limit or Stop" ;;
        *) usage "-f FILE [-l SECONDS] | -i | -q" ;;
        esac
        shift
    done
    [ -n "$file" ] || file=$HOME/TermuxAudioRecording_$(date +%Y-%m-%d_%H-%M-%S).m4a
    # Termux's default limit is 15 minutes and 0 means none; termios record
    # stops at 600 s.
    case $file in *.m4a|*.wav) ;; *) file=$file.m4a ;; esac
    case $limit in ''|0) limit=600 ;; esac
    [ "$limit" -le 600 ] 2>/dev/null || limit=600
    echo "Recording started: $file (until Stop is tapped or $limit s pass)"
    termios record -d "$limit" -- "$file" > /dev/null || exit $?
    echo "Recording finished: $file" ;;

download)
    path=''
    while [ $# -gt 0 ]; do
        case $1 in
        -t|-d) ignored "$1"; shift ;;
        -p) path=$2; shift ;;
        *) break ;;
        esac
        shift
    done
    [ $# -eq 1 ] || usage "[-t TITLE] [-d DESCRIPTION] URL"
    if [ -z "$path" ]; then
        directory=$HOME/storage/downloads
        [ -d "$directory" ] || directory=.
        name=${1%%\?*}
        name=${name##*/}
        [ -n "$name" ] || name=download
        path=$directory/$name
    fi
    termios download -o "$path" -- "$1" > /dev/null ;;

job-scheduler)
    # Jobs for termios jobd, named termux-job-ID: a periodic job is a
    # schedule, a one-off job is queued at once. They run while the guest
    # runs and termios jobd is started (termios service enable jobd).
    script='' id=0 period=0 action=schedule
    while [ $# -gt 0 ]; do
        case $1 in
        -s|--script) script=$2; shift ;;
        --job-id) id=$2; shift ;;
        --period-ms) period=$2; shift ;;
        -p|--pending) action=pending ;;
        --cancel) action=cancel ;;
        --cancel-all) action=cancel-all ;;
        --network) [ "$2" = any ] || ignored "--network $2"; shift ;;
        --battery-not-low) [ "$2" = true ] || ignored "--battery-not-low $2"; shift ;;
        --storage-not-low|--charging|--persisted)
            [ "$2" = false ] || ignored "$1 $2 (a schedule always persists)"; shift ;;
        --trigger-content-uri|--trigger-content-flag) ignored "$1"; shift ;;
        *) usage "[-s SCRIPT] [--job-id ID] [--period-ms MS] [--pending] [--cancel] [--cancel-all]" ;;
        esac
        shift
    done
    for number in "$id" "$period"; do
        case $number in
        ''|*[!0-9]*) usage "[-s SCRIPT] [--job-id ID] [--period-ms MS] [--pending] [--cancel] [--cancel-all]" ;;
        esac
    done
    # Decimal, as Termux reads them: leading zeros would make $(( )) read
    # octal.
    id=${id#"${id%%[!0]*}"}; id=${id:-0}
    period=${period#"${period%%[!0]*}"}; period=${period:-0}
    [ "${#id}" -le 9 ] || die "--job-id $id is too large"
    [ "${#period}" -le 12 ] || die "--period-ms $period is too large"
    job=termux-job-$id
    case $action in
    pending) exec termios job schedule list ;;
    cancel)
        # A schedule, or a one-off job still waiting; either may be gone.
        removed=1
        termios job schedule remove "$job" > /dev/null 2>&1 && removed=0
        for one in $(termios job list --state submitted,queued,waiting 2>/dev/null | awk -v p="$job-" 'index($1, p) == 1 { print $1 }'); do
            termios job cancel "$one" > /dev/null 2>&1 && removed=0
        done
        [ $removed = 0 ] || die "no pending job $id"
        echo "Cancelled job $id" ;;
    cancel-all)
        for one in $(termios job schedule list 2>/dev/null | awk 'index($1, "termux-job-") == 1 { print $1 }'); do
            termios job schedule remove "$one" > /dev/null && echo "Cancelled schedule ${one#termux-job-}"
        done
        for one in $(termios job list --state submitted,queued,waiting 2>/dev/null | awk 'index($1, "termux-job-") == 1 { print $1 }'); do
            termios job cancel "$one" > /dev/null && echo "Cancelled job $one"
        done ;;
    schedule)
        [ -n "$script" ] || usage "-s SCRIPT [--job-id ID] [--period-ms MS]"
        case $script in /*) ;; *) script=$(pwd)/$script ;; esac
        [ -f "$script" ] || die "no such script: $script"
        run=''
        [ -x "$script" ] || run=/bin/sh
        if [ "$period" -gt 0 ]; then
            # Android runs a periodic job at most every 15 minutes; termios
            # jobd at most every minute.
            seconds=$(( (period + 999) / 1000 ))
            [ "$seconds" -ge 60 ] || seconds=60
            termios job schedule add "$job" --every "$seconds" --replace -- $run "$script" > /dev/null || exit 1
            echo "Scheduled job $id every $seconds seconds: $script"
        else
            one=$(termios job add --id "$job-$(date +%s)-$$" -- $run "$script") || exit 1
            echo "Queued job $id as $one: $script"
        fi ;;
    esac ;;

wake-lock|wake-unlock)
    # Keep-alive under Termux's names: termios-wake-lock and -unlock where
    # Termios ships them, termios keepalive otherwise.
    if command -v "termios-$name" > /dev/null 2>&1; then exec "termios-$name" "$@"; fi
    if [ "$name" = wake-lock ]; then exec termios keepalive on; fi
    exec termios keepalive off ;;

fingerprint)
    title="Authenticate"
    while [ $# -gt 0 ]; do
        case $1 in
        -t) title=$2; shift ;;
        -d|-s|-c) ignored "$1"; shift ;;
        *) usage "[-t TITLE] [-d DESCRIPTION] [-s SUBTITLE] [-c CANCEL]" ;;
        esac
        shift
    done
    termios auth -b -- "$title" > /dev/null 2> /tmp/termux-fingerprint.$$
    status=$?
    error=$(head -c 300 /tmp/termux-fingerprint.$$)
    rm -f /tmp/termux-fingerprint.$$
    case $status in
    0) echo '{"errors":[],"failed_attempts":null,"auth_result":"AUTH_RESULT_SUCCESS"}' ;;
    1) printf '{"errors":[%s],"failed_attempts":null,"auth_result":"AUTH_RESULT_FAILURE"}\n' "$(json "$error")" ;;
    *) printf '{"errors":[%s],"failed_attempts":null,"auth_result":"AUTH_RESULT_UNKNOWN"}\n' "$(json "$error")"
       exit "$status" ;;
    esac ;;

storage-get)
    [ $# -eq 1 ] || usage "OUTPUT-FILE"
    [ ! -d "$1" ] || die "$1 is a directory; give the name of the file to write"
    # The Files picker, as Termux opens Android's: any file the user picks.
    directory=$(mktemp -d "${TMPDIR:-/tmp}/termux-storage.XXXXXX") || exit 1
    termios files --to "$directory" > /dev/null
    status=$?
    # The first entry, whatever its name holds (newlines included).
    picked=
    for entry in "$directory"/* "$directory"/.[!.]* "$directory"/..?*; do
        if [ -e "$entry" ] || [ -L "$entry" ]; then picked=$entry; break; fi
    done
    if [ "$status" -eq 0 ] && [ -n "$picked" ]; then
        mv -- "$picked" "$1" || status=1
    elif [ "$status" -eq 0 ]; then
        status=1
    fi
    rm -rf "$directory"
    exit "$status" ;;

setup-storage)
    cat >&2 <<'EOF'
termux-setup-storage: iOS has no shared storage to grant. Folders from the
Files app are mounted instead; pick one now, and it appears at
~/storage/shared (more with: termios files --at DIRECTORY).
EOF
    if termios help 2>/dev/null | grep -q '^  files '; then
        mkdir -p "$HOME/storage"
        exec termios files -d --at "$HOME/storage/shared"
    fi
    die "this Termios version has no termios files command; use Settings > Mounts" ;;

info)
    termios version || exit $?
    echo
    echo "Device and app:"
    termios info
    echo
    echo "Packages: Alpine Linux (apk); pkg wraps it."
    if [ -r /etc/alpine-release ]; then echo "Alpine release: $(cat /etc/alpine-release)"; fi ;;

reload-settings)
    echo "termux-reload-settings: nothing to reload; Termios applies its settings at once" >&2 ;;

api-start|api-stop)
    # Termux starts and stops a service of its API app; the termios commands
    # need none.
    ;;

audio-info)
    [ $# -eq 0 ] || usage ""
    # Termux's fields from termios audio: the output's sample rate and route.
    # iOS reports no buffer sizes (null); Termux leaves out the low-latency
    # and power-saving fields when they equal the plain ones.
    audio=$(termios audio) || exit $?
    rate=$(printf '%s\n' "$audio" | value sample_rate)
    case $rate in
    ''|null) rate=null quoted=null ;;
    *) rate=$(awk -v r="$rate" 'BEGIN { printf "%d", r + 0.5 }'); quoted="\"$rate\"" ;;
    esac
    outputs=$(printf '%s\n' "$audio" | value outputs)
    bluetooth=false headset=false
    case $outputs in *'"type":"BluetoothA2DPOutput"'*) bluetooth=true ;; esac
    case $outputs in *'"type":"Headphones"'*) headset=true ;; esac
    printf '{"PROPERTY_OUTPUT_SAMPLE_RATE":%s,"PROPERTY_OUTPUT_FRAMES_PER_BUFFER":null,' "$quoted"
    printf '"AUDIOTRACK_SAMPLE_RATE":%s,"AUDIOTRACK_BUFFER_SIZE_IN_FRAMES":null,' "$rate"
    printf '"BLUETOOTH_A2DP_IS_ON":%s,"WIREDHEADSET_IS_CONNECTED":%s}\n' "$bluetooth" "$headset" ;;

volume)
    # iOS has one output volume, which apps can read but not set: it is
    # the music stream here, in percent. The other streams are left out.
    case $# in
    0) ;;
    2) impossible "apps cannot set the volume (use the volume buttons or Control Center)" ;;
    *) usage "[STREAM VOLUME]" ;;
    esac
    level=$(termios audio | value output_volume) || exit 1
    case $level in
    ''|null|-*) die "termios audio did not report the volume" ;;
    esac
    awk -v v="$level" 'BEGIN { printf "[{\"stream\":\"music\",\"volume\":%d,\"max_volume\":100}]\n", v * 100 + 0.5 }' ;;

change-repo)
    cat <<'EOF'
Termios uses Alpine Linux packages. The mirrors are listed in
/etc/apk/repositories; edit that file (one URL per line) and run
"apk update" to change them.
EOF
    ;;

wifi-connectioninfo|wifi-scaninfo|wifi-enable)
    impossible "apps cannot read or change Wi-Fi details without an entitlement free accounts lack (termios network shows interfaces and addresses)" ;;
telephony-call)
    # As termux-open tel:NUMBER: iOS shows the number and asks before it
    # calls. Spaces and hyphens are only separators; '+' may only lead. The
    # Phone app does not dial a tel: link that holds '*' or '#'.
    [ $# -eq 1 ] || usage "NUMBER"
    number=$(printf '%s' "$1" | tr -d ' -')
    case $number in
    *[*#]*) die "iOS does not dial service codes from a link" ;;
    ''|*[!0-9+]*|?*+*) die "not a phone number: digits, a leading +, spaces and hyphens" ;;
    *[0-9]*) ;;
    *) die "not a phone number: no digits" ;;
    esac
    [ "${#1}" -le 48 ] && [ "${#number}" -le 32 ] || die "not a phone number: too long"
    exec termios open -a -- "tel:$number" ;;
telephony-cellinfo|telephony-deviceinfo)
    impossible "apps cannot read the cellular network or device identity" ;;
sms-list|sms-inbox)
    impossible "apps cannot read text messages" ;;
sms-send)
    # iOS allows only a prefilled message that the user sends.
    not_provided "iOS does not let apps send text messages themselves (termux-open sms:NUMBER opens Messages)" ;;
contact-list)
    # iOS allows it with the Contacts permission; for privacy, Termios
    # hands over only contacts the user picks.
    not_provided "Termios does not read the whole address book (termios contacts returns the contacts the user picks)" ;;
call-log)
    impossible "apps cannot read the call history" ;;
media-player)
    # Termux's messages, from termios media and its JSON state.
    action=$1
    [ $# -gt 0 ] && shift
    case $action in
    ''|help)
        # As Termux: the commands, with status 0.
        printf 'Usage: termux-media-player cmd [args]\n\n'
        printf '%-11s %s\n' help 'Shows this help' info 'Displays current playback information' \
            play 'Resumes playback if paused' 'play <file>' 'Plays specified media file' pause 'Pauses playback' \
            stop 'Quits playback'
        exit 0 ;;
    play) [ $# -gt 0 ] || action=resume ;;
    esac
    media_time() {
        awk -v t="$1" 'BEGIN { t = int(t); h = int(t / 3600); m = int(t % 3600 / 60); s = t % 60
            if (h > 0) printf "%02d:", h; printf "%02d:%02d", m, s }'
    }
    info=$(termios media info) || exit $?
    state=$(printf '%s\n' "$info" | value state)
    track=$(printf '%s\n' "$info" | value file)
    track=${track##*/}
    position="$(media_time "$(printf '%s\n' "$info" | value position)") / $(media_time "$(printf '%s\n' "$info" | value duration)")"
    case $action in
    info)
        case $state in
        playing) printf 'Status: Playing\nTrack: %s\nCurrent Position: %s\n' "$track" "$position" ;;
        paused) printf 'Status: Paused\nTrack: %s\nCurrent Position: %s\n' "$track" "$position" ;;
        *) echo "No track currently!" ;;
        esac ;;
    play)
        termios media play "$1" > /dev/null || exit $?
        echo "Now Playing: ${1##*/}" ;;
    pause)
        case $state in
        playing) termios media pause || exit $?; echo "Paused playback" ;;
        paused) echo "Playback already paused" ;;
        *) echo "No track to pause" ;;
        esac ;;
    resume)
        case $state in
        playing) printf 'Already playing track!\nTrack: %s\nCurrent Position: %s\n' "$track" "$position" ;;
        paused) termios media resume || exit $?
            printf 'Resumed playback\nTrack: %s\nCurrent Position: %s\n' "$track" "$position" ;;
        *) printf 'No previous track to resume!\nPlease supply a new media file\n' ;;
        esac ;;
    stop)
        case $state in
        playing|paused) termios media stop || exit $?; printf 'Stopped playback\nTrack cleared\n' ;;
        *) echo "No track to stop" ;;
        esac ;;
    *) echo "Unknown command: $action"; exit 1 ;;
    esac ;;
infrared-frequencies|infrared-transmit|nfc|usb)
    impossible "there is no API for this hardware" ;;
wallpaper)
    impossible "apps cannot set the wallpaper" ;;

saf-managedir)
    not_provided "folders are mounted from the Files app instead: termios files -d mounts one and prints its path, which the other termux-saf-* commands take" ;;

saf-*)
    # Termux's storage access framework commands over the folders mounted
    # from the Files app (termios mounts list): a document is named by its
    # path in place of a content:// URI. A path is resolved ('..' and
    # symbolic links included) and has to stay inside a mounted folder;
    # termux-saf-rm resolves only the folder that holds the last name.
    # termux-saf-rm exits 2 where Termux does (no such document).
    missing=1
    [ "$name" = saf-rm ] && missing=2
    case $name in
    saf-dirs) [ $# -eq 0 ] || usage "" ;;
    saf-ls|saf-stat|saf-read|saf-write|saf-rm) [ $# -eq 1 ] || usage "PATH" ;;
    saf-mkdir) [ $# -eq 2 ] || usage "FOLDER NAME" ;;
    saf-create)
        if [ "$1" = -t ]; then
            [ $# -ge 2 ] || usage "[-t TYPE] FOLDER NAME"
            ignored -t
            shift 2
        fi
        [ $# -eq 2 ] || usage "[-t TYPE] FOLDER NAME" ;;
    *) echo "termux-compat: unknown command $name" >&2; exit 127 ;;
    esac
    mounts=$(termios mounts list) || die "cannot list the folders mounted from Files (termios mounts list)"
    mounts=$(printf '%s\n' "$mounts" | tr '{' '\n' | sed -n 's/.*"mounted":true.*"path":"\([^"]*\)".*/\1/p')
    # saf_inside PATH: when the resolved PATH is a mounted folder or inside
    # one, sets saf_real (the resolved path), saf_root (that folder,
    # resolved) and saf_uri (the path under the mount point as listed).
    saf_inside() {
        saf_real=$(realpath "$1" 2> /dev/null) || return 1
        while IFS= read -r point; do
            [ -n "$point" ] || continue
            saf_root=$(realpath "$point" 2> /dev/null) || continue
            [ "$saf_root" != / ] || continue
            case $saf_real in
            "$saf_root") saf_uri=$point; return 0 ;;
            "$saf_root"/*) saf_uri=$point${saf_real#"$saf_root"}; return 0 ;;
            esac
        done <<EOF
$mounts
EOF
        return 1
    }
    # saf_path PATH: as saf_inside, or exits with a message.
    saf_path() {
        case $1 in
        *://*) echo "$me: $1: give the path of a file or folder under a mounted folder in place of a URI" >&2
            exit "$missing" ;;
        /*) set -- "$1" "$1" ;;
        *) set -- "$1" "./$1" ;;
        esac
        if [ ! -e "$2" ]; then echo "$me: $1: no such file or folder" >&2; exit "$missing"; fi
        if ! saf_inside "$2"; then
            echo "$me: $1: not under a folder mounted from Files (termios mounts list)" >&2
            exit "$missing"
        fi
    }
    # The type Android would give: from the name, as its MimeTypeMap does.
    saf_type() {
        case $(printf '%s' "$1" | tr '[:upper:]' '[:lower:]') in
        *.txt|*.log|*.conf|*.ini|*.sh|*.py|*.c|*.h) echo text/plain ;;
        *.md) echo text/markdown ;;
        *.html|*.htm) echo text/html ;;
        *.css) echo text/css ;;
        *.csv) echo text/csv ;;
        *.js) echo text/javascript ;;
        *.json) echo application/json ;;
        *.xml) echo text/xml ;;
        *.pdf) echo application/pdf ;;
        *.zip) echo application/zip ;;
        *.gz|*.tgz) echo application/gzip ;;
        *.tar) echo application/x-tar ;;
        *.jpg|*.jpeg) echo image/jpeg ;;
        *.png) echo image/png ;;
        *.gif) echo image/gif ;;
        *.heic) echo image/heic ;;
        *.webp) echo image/webp ;;
        *.svg) echo image/svg+xml ;;
        *.mp3) echo audio/mpeg ;;
        *.m4a|*.aac) echo audio/mp4 ;;
        *.wav) echo audio/x-wav ;;
        *.ogg) echo audio/ogg ;;
        *.flac) echo audio/flac ;;
        *.mp4|*.m4v) echo video/mp4 ;;
        *.mov) echo video/quicktime ;;
        *.webm) echo video/webm ;;
        *) echo application/octet-stream ;;
        esac
    }
    # saf_stat REAL URI NAME: one entry as termux-saf-stat and -ls print it.
    saf_stat() {
        modified=$(stat -c %Y "$1" 2> /dev/null) && modified=,\"last_modified\":${modified}000
        if [ -d "$1" ]; then
            printf '{"name":%s,"type":"vnd.android.document/directory","uri":%s%s}' \
                "$(json "$3")" "$(json "$2")" "$modified"
        else
            printf '{"name":%s,"type":"%s","uri":%s%s,"length":%s}' "$(json "$3")" "$(saf_type "$3")" \
                "$(json "$2")" "$modified" "$(stat -c %s "$1" 2> /dev/null || echo null)"
        fi
    }
    case $name in
    saf-dirs)
        out=''
        while IFS= read -r point; do
            [ -n "$point" ] && [ -d "$point" ] && saf_inside "$point" || continue
            out="$out${out:+,}$(saf_stat "$saf_real" "$saf_uri" "${saf_uri##*/}")"
        done <<EOF
$mounts
EOF
        printf '[%s]\n' "$out" ;;
    saf-stat)
        saf_path "$1"
        printf '%s\n' "$(saf_stat "$saf_real" "$saf_uri" "${saf_uri##*/}")" ;;
    saf-ls)
        saf_path "$1"
        [ -d "$saf_real" ] || die "$1: not a folder"
        folder=$saf_real folder_uri=$saf_uri out=''
        # Every entry, dot files included; links that lead outside the
        # mounted folders are left out.
        for entry in "$folder"/* "$folder"/.[!.]* "$folder"/..?*; do
            [ -e "$entry" ] && saf_inside "$entry" || continue
            out="$out${out:+,}$(saf_stat "$saf_real" "$folder_uri/${entry##*/}" "${entry##*/}")"
        done
        printf '[%s]\n' "$out" ;;
    saf-read)
        saf_path "$1"
        [ -f "$saf_real" ] || die "$1: not a file"
        exec cat "$saf_real" ;;
    saf-write)
        # Replaces the contents of an existing file with stdin.
        saf_path "$1"
        [ -f "$saf_real" ] || die "$1: not a file (termux-saf-create makes one)"
        cat > "$saf_real" || exit 1 ;;
    saf-rm)
        # The last name is removed as it is given: a symbolic link is
        # removed as a link, never what it points to. Only the folder that
        # holds it is resolved, and it has to be inside a mounted folder.
        path=$1
        while :; do case $path in ?*/) path=${path%/} ;; *) break ;; esac; done
        base=${path##*/}
        case $path in
        */*) dir=${path%/*}; [ -n "$dir" ] || dir=/ ;;
        *) dir=. ;;
        esac
        case $base in ''|.|..) die "$1: not the name of a file or folder" ;; esac
        # No mounted folder is removed, also one mounted inside another.
        if [ ! -L "$path" ] && [ -e "$path" ] && real=$(realpath "$path" 2> /dev/null); then
            while IFS= read -r point; do
                [ -n "$point" ] && [ "$(realpath "$point" 2> /dev/null)" = "$real" ] &&
                    die "$1 is a mounted folder itself (termios mounts remove NAME unmounts it)"
            done <<EOF
$mounts
EOF
        fi
        saf_path "$dir"
        target=$saf_real/$base
        if [ ! -e "$target" ] && [ ! -L "$target" ]; then echo "$me: $1: no such file or folder" >&2; exit 2; fi
        rm -rf -- "$target" || exit 1 ;;
    saf-create|saf-mkdir)
        case $2 in
        ''|.|..|*/*) die "$2: not a valid name" ;;
        esac
        saf_path "$1"
        [ -d "$saf_real" ] || die "$1: not a folder"
        # As on Android, a name already in use gets a number: "notes (1).txt".
        stem=${2%.*} extension=''
        if [ -n "$stem" ] && [ "$stem" != "$2" ]; then extension=.${2##*.}; else stem=$2; fi
        candidate=$2 number=0
        while :; do
            target=$saf_real/$candidate
            # A name in use, by anything (a link, a FIFO, a device), is never
            # opened: the shell's noclobber opens what is not a regular file.
            if [ -e "$target" ] || [ -L "$target" ]; then
                :
            elif [ "$name" = saf-mkdir ]; then
                mkdir "$target" 2> /dev/null && break
            else
                (set -C; : > "$target") 2> /dev/null && break
            fi
            [ -e "$target" ] || [ -L "$target" ] || die "cannot create $saf_uri/$candidate"
            number=$((number + 1))
            [ "$number" -le 99 ] || die "cannot find a free name for $2 in $saf_uri"
            candidate="$stem ($number)$extension"
        done
        printf '%s\n' "$saf_uri/$candidate" ;;
    esac ;;
notification-channel)
    impossible "iOS has no notification channels (termux-notification --group groups notifications, --priority low delivers them quietly)" ;;
notification-list)
    impossible "apps cannot read other apps' notifications (termios notify --list lists Termios's own)" ;;
keystore)
    not_provided "termios secret stores secret values, not signing keys, and is not a stand-in for Android's keystore" ;;
media-scan)
    not_provided "iOS has no shared media index; to add a picture or video to Photos, run termios share FILE and choose Save Image or Save Video" ;;

pkg)
    # Termux's package front end over Alpine's apk. Package names differ
    # between the two distributions.
    me=pkg
    verb=$1
    [ $# -gt 0 ] && shift
    case $verb in
    install|i|add) exec apk add "$@" ;;
    uninstall|remove|rm) exec apk del "$@" ;;
    reinstall) exec apk fix "$@" ;;
    update|up) exec apk update ;;
    upgrade|ug) apk update && exec apk upgrade "$@" ;;
    search|se) exec apk search "$@" ;;
    show|sh) exec apk info -a "$@" ;;
    list-installed|list-i) exec apk info -v ;;
    list-all|list-a) exec apk search -v ;;
    files) exec apk info -L "$@" ;;
    clean) exec apk cache clean ;;
    ''|help|-h|--help)
        cat <<'EOF'
usage: pkg COMMAND [PACKAGES...]  (runs Alpine's apk)
  install, uninstall, reinstall, update, upgrade, search, show,
  list-installed, list-all, files, clean
EOF
        [ -n "$verb" ] ;;
    *) usage "install|uninstall|update|upgrade|search|show|list-installed|files ... (see pkg help)" ;;
    esac ;;

*)
    echo "termux-compat: unknown command $name" >&2
    exit 127 ;;
esac
