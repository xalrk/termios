# The first terminal session of the touch checks (tests/sim/touch). The test
# passes it in the launch command. It writes two helper scripts and starts an
# interactive shell whose prompt starts with a magenta block, which the test
# finds in screenshots:
#   sh t   a red block, then 300 numbered lines (scrollback to swipe through)
#   sh a   a full-screen program on the alternate screen: it waits for the
#          first key and shows a blue block if that key is an arrow, which is
#          what a swipe there turns into
#   sh w   long lines of words, then a green block if termios doctor terminal
#          counts lines wrapped at words
#   sh c   a green block if its argument is a number (what the test copied)
#   sh d N counts the Backspaces that arrive in N seconds; the second time, a
#          green block if the longer hold deleted faster at its end
#   sh s   four permission prompts: sudo (short, long, short) and the clipboard
# The input the program received goes to /root/touch-alt-input.txt.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TERM=xterm-256color
cd /root || exit 1
cat > /root/t <<'EOF'
printf '\033[48;2;230;0;0m        \033[0m top\n'
seq 300
EOF
cat > /root/a <<'EOF'
printf '\033[?1049h\033[2J\033[Hfull screen: waiting for a swipe\r\n'
old=$(stty -g)
stty raw -echo
got=$(timeout 40 dd bs=1 count=3 2>/dev/null | od -An -tx1 | tr -d ' \n')
printf '%s\n' "$got" > /root/touch-alt-input.txt
case $got in
1b5b41|1b5b42|1b4f41|1b4f42) printf '\033[3;1H\033[48;2;0;150;235m        \033[0m arrow received' ;;
*) printf '\033[3;1Hno arrow: %s' "$got" ;;
esac
sleep 6
# The rest of a swipe arrives as more arrows: drop it before the shell reads.
stty raw -echo min 0 time 3
while [ "$(dd bs=256 count=1 2>/dev/null | wc -c)" -gt 0 ]; do :; done
stty "$old"
printf '\033[?1049l'
EOF
cat > /root/w <<'EOF'
for i in 1 2 3; do
    echo "Wrap at words: a long line of plain output moves each word that does not fit to the next row, so that words such as extraordinary, interconnected and typewriter stay whole."
done
count=$(termios doctor terminal 2>/dev/null | sed -n 's/.* \([0-9][0-9]*\) lines wrapped at words.*/\1/p')
if [ "${count:-0}" -gt 0 ]; then
    printf '\033[48;2;0;200;80m        \033[0m %s lines wrapped at words\n' "$count"
else
    echo "no lines wrapped at words: ${count:-no report}"
fi
EOF
cat > /root/c <<'EOF'
case $1 in
'' | *[!0-9]*) echo "not a number: $1" ;;
*) printf '\033[48;2;0;200;80m        \033[0m copied %s\n' "$1" ;;
esac
EOF
cat > /root/d <<'EOF'
old=$(stty -g)
stty raw -echo
n=$(timeout "$1" dd bs=1 2>/dev/null | tr -cd '\177' | wc -c)
stty "$old"
before=$(cat /root/touch-delete.txt 2>/dev/null)
echo $n >> /root/touch-delete.txt
echo "$n deleted"
[ -n "$before" ] && [ $((n - before)) -gt 60 ] && printf '\033[48;2;0;200;80m        \033[0m faster\n'
EOF
cat > /root/s <<'EOF'
su -s /bin/sh nobody -c 'cd /tmp && /usr/local/bin/sudo /usr/bin/id -u' >> /root/touch-sudo.txt 2>&1
w='the quick brown fox jumps over the lazy dog'
su -s /bin/sh nobody -c "cd /tmp && /usr/local/bin/sudo /bin/echo $w $w $w $w" >> /root/touch-sudo.txt 2>&1
sleep 5
su -s /bin/sh nobody -c 'cd /tmp && /usr/local/bin/sudo /usr/bin/id -g' >> /root/touch-sudo.txt 2>&1
sleep 2
head -c 1 /dev/clipboard > /dev/null 2> /root/touch-clipboard.txt
EOF
PS1="$(printf '\033[48;2;220;0;220m')>>>>$(printf '\033[0m') "
export PS1
echo ready > /root/.touch-ready
exec /bin/sh -i
