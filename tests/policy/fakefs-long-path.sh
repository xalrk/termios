#!/usr/bin/env bash
# A root archive whose entry names or hard-link targets are longer than the
# guest's MAX_PATH is imported with those entries skipped (tools/fakefs.c,
# path_normalize), instead of overflowing a stack buffer. Usage:
# fakefs-long-path.sh PATH/TO/fakefsify
set -euo pipefail
FAKEFSIFY=${1:?usage: fakefs-long-path.sh FAKEFSIFY}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
python3 -I - "$TMP/long.tar.gz" <<'PY'
import io
import sys
import tarfile

with tarfile.open(sys.argv[1], "w:gz", format=tarfile.PAX_FORMAT) as tar:
    def add(name, data=b"x"):
        info = tarfile.TarInfo(name)
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))
    directory = tarfile.TarInfo("etc")
    directory.type = tarfile.DIRTYPE
    tar.addfile(directory)
    add("etc/kept", b"kept\n")
    add("a/" + "b" * (1 << 18))                 # one name of 256 KiB
    add("/".join(["c" * 200] * 30) + "/f")     # 30 components, about 6 KiB
    link = tarfile.TarInfo("etc/link")
    link.type = tarfile.LNKTYPE
    link.linkname = "d/" + "e" * 8192
    tar.addfile(link)
    add("etc/after", b"after\n")
PY
status=0
"$FAKEFSIFY" "$TMP/long.tar.gz" "$TMP/fake" 2>"$TMP/err" || status=$?
if [ "$status" != 0 ]; then
    head -c 2000 "$TMP/err"
    echo "fakefs-long-path: fakefsify failed with status $status"
    exit 1
fi
if [ "$(grep -c 'longer than' "$TMP/err")" != 3 ]; then
    head -c 2000 "$TMP/err"
    echo "fakefs-long-path: expected 3 warnings"
    exit 1
fi
if [ "$(cat "$TMP/fake/data/etc/kept")" != kept ] || [ "$(cat "$TMP/fake/data/etc/after")" != after ]; then
    echo "fakefs-long-path: the other entries were not imported"
    exit 1
fi
echo "fakefs-long-path-ok"
