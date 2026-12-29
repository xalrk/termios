# Runs as the first terminal session in the launch check of
# .github/workflows/sim-tests.yml, which passes it in the launch command for
# that launch only. Leaves markers and results in /root for the workflow, then
# starts the usual login shell. Its stdout is the session's terminal.
# With --no-selftest it leaves out termios selftest --quick, which the
# workflow then runs in self-test mode (tests/sim/selftest.sh).
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
cd /root || exit 1
echo launch-ok > /root/.termios-launch-check
r=/root/.termios-launch-results.txt
{
    echo "stty size: $(stty size 2>&1)"
    echo "stty -a: $(stty -a 2>&1 | head -n 1)"
    echo "clipboard write: $(printf before > /dev/clipboard 2>&1; echo $?)"
} >"$r" 2>&1
# OSC 52 (set the clipboard to "hi") and OSC 9 (notification) on the terminal.
printf '\033]52;c;aGk=\007'
printf '\033]9;Termios launch check OSC 9\007'
sleep 2
{
    echo "clipboard after OSC 52: $(cat /dev/clipboard 2>&1)"
    echo "font_size before: $(cat /proc/ish/defaults/font_size 2>&1)"
} >>"$r" 2>&1
if [ "${1-}" = --no-selftest ]; then
    echo "selftest: left to the self-test run" >>"$r"
elif command -v termios >/dev/null 2>&1 && termios help 2>/dev/null | grep -q selftest; then
    timeout 900 termios selftest --quick >/root/.termios-selftest.log 2>&1
    echo "selftest exit $?" >>"$r"
else
    echo "selftest: not in this build" >>"$r"
fi
# A hostile font size; the workflow relaunches the app afterwards.
{
    echo "font_size write 100000: $(printf 100000 > /proc/ish/defaults/font_size 2>&1; echo $?)"
    echo "font_size after: $(cat /proc/ish/defaults/font_size 2>&1)"
} >>"$r" 2>&1
echo done >/root/.termios-launch-done
exec /bin/login -f root
