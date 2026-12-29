#!/bin/sh
# Runs inside the guest on a Mac (tests/regress/run_darwin.sh), as root:
# spelling.sh 1|2|3 FOLDER. The volume of the mounted folder takes a name in
# other case and in the other Unicode form for the same file, and every
# spelling has the owner and mode of the file. The second session, a new
# start of the kernel, asks for the other spellings first. Before the third
# another program replaced two files, and meta.db is a copy.
phase=$1
M=$2
nfc=$(printf 'caf\303\251')
nfd=$(printf 'cafe\314\201')
failed=0

ok() { # WHAT COMMAND...
    what=$1
    shift
    if "$@"; then echo "ok   $M: $what"; else echo "FAIL $M: $what"; failed=1; fi
}
is() { # NAME OWNER:GROUP MODE
    found=$(stat -c '%u:%g %a' "$M/$1" 2>&1)
    test "$found" = "$2 $3" || { echo "     $1: $found"; return 1; }
}
as() { su -s /bin/sh walker -c "$1" > /dev/null 2>&1; }
closed() { # NAME: the login user neither reads, changes, nor opens it up
    if as "cat '$M/$1'"; then echo "     $1 was read"; return 1; fi
    if as "echo x >> '$M/$1'"; then echo "     $1 was changed"; return 1; fi
    if as "chmod 666 '$M/$1'"; then echo "     $1 was opened"; return 1; fi
}
private() { (umask 077; echo secret > "$M/$1"); }
listed() { ls "$M" | grep -Fxq "$1"; }
gone() { test ! -e "$M/$1"; }

others() { # DIR: other spellings of the files of root's in it
    ok 'other case' closed "$1/SECRET.txt"
    ok 'other case on the way' closed "$(echo "$1" | tr a-z A-Z)/secret.txt"
    ok 'other Unicode form' closed "$1/$nfd"
    ok 'other Unicode form on the way' closed "$1/dir-$nfd/inner"
    ok 'the name itself' closed "$1/secret.txt"
    ok 'other case, again' closed "$1/Secret.TXT"
    ok 'all show the same' is "$1/SECRET.TXT" 0:0 600
}
fresh() { # a file, a folder, and a file in it that another program made
    ok 'a file from the host' is "$1.txt" 1000:1000 644
    ok 'a folder from the host' is "$1-dir" 1000:1000 755
    ok 'a file in it' is "$1-dir/inner.txt" 1000:1000 644
    ok 'an accented name from the host' is "$1-$nfc" 1000:1000 644
    ok 'the login user changes them' as "echo x >> '$M/$1.txt' && echo x >> '$M/$1-dir/inner.txt' && echo x > '$M/$1-dir/new'"
}

if [ "$phase" = 1 ]; then
    grep -q '^walker:' /etc/passwd || adduser -D -u 1000 walker || exit 1
    fresh host
    for d in first later; do
        mkdir "$M/$d" "$M/$d/dir-$nfc" && private "$d/secret.txt" && private "$d/$nfc" && private "$d/dir-$nfc/inner"
    done
    others first

    private change.txt
    chmod 640 "$M/CHANGE.txt"
    ok 'chmod by one spelling' is change.txt 0:0 640
    chown 7:8 "$M/change.txt"
    ok 'chown by the other' is CHANGE.TXT 7:8 640

    private move.txt
    ok 'rename to other case' mv "$M/move.txt" "$M/MOVE.txt"
    ok 'the new case is listed' listed MOVE.txt
    ok 'the old one is not' eval '! listed move.txt'
    ok 'the entry stays' is MOVE.txt 0:0 600
    ok 'by the old case too' closed move.txt

    private remove.txt
    ok 'there by other case' is REMOVE.txt 0:0 600
    rm "$M/REMOVE.txt"
    ok 'unlink removes both' eval 'gone remove.txt && gone REMOVE.txt'
    private remove.txt
    ok 'a new file after it' closed REMOVE.txt

    private old-time.txt
    touch -d '2000-01-01 00:00:00' "$M/old-time.txt"
    ok 'root'"'"'s file with an old time' closed old-time.txt
    echo 'echo ran' > "$M/script.sh"
    chmod 755 "$M/script.sh"
    touch -d '2000-01-01 00:00:00' "$M/script.sh"
    ok 'a script with an old time' is script.sh 0:0 755
    mkdir "$M/old-dir" && chmod 700 "$M/old-dir" && touch -d '2000-01-01 00:00:00' "$M/old-dir"
    ok 'a folder with an old time' is old-dir 0:0 700

    mkdir "$M/Docs"
    private Docs/plan
    ok 'a file by its folder in other case' closed docs/plan
    mv "$M/Docs" "$M/Old"
    ok 'after the folder was renamed' closed Old/plan
    ok 'and by other case' closed OLD/plan
    echo old > "$M/pair-a" && ln "$M/pair-a" "$M/pair-b"
    ok 'two names' is pair-b 0:0 644
elif [ "$phase" = 3 ]; then
    ok 'a new file at an old name' grep -q 'new text' "$M/Docs/plan"
    ok 'is the login user'"'"'s' is Docs/plan 1000:1000 644
    ok 'the renamed one' grep -q secret "$M/Old/plan"
    ok 'is root'"'"'s' closed Old/plan
    ok 'a file replaced by another' grep -q 'new text' "$M/pair-b"
    ok 'its former other name' grep -q old "$M/pair-a"
    others first
    ok 'a changed file' is Change.txt 7:8 640
    ok 'a script with an old time' is script.sh 0:0 755
else
    fresh next
    others later
    others first
    ok 'a changed file' is Change.txt 7:8 640
    ok 'a renamed file' is move.TXT 0:0 600
fi
[ "$failed" = 0 ] && echo "spelling $phase ok"
exit "$failed"
