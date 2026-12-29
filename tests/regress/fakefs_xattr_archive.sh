#!/usr/bin/env bash
# Extended attributes of a root archive are imported and exported again
# (tools/fakefs.c), except security.capability, which gives no capabilities
# in the guest; an archive without any makes the database it always made.
# Usage: fakefs_xattr_archive.sh PATH/TO/fakefsify
set -euo pipefail
FAKEFSIFY=${1:?usage: fakefs_xattr_archive.sh FAKEFSIFY}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
ln -s "$(realpath "$FAKEFSIFY")" "$TMP/fakefsify"
ln -s "$(realpath "$FAKEFSIFY")" "$TMP/unfakefsify"
python3 -I - "$TMP" <<'PY'
import io, sqlite3, subprocess, sys, tarfile
tmp = sys.argv[1]
P = "SCHILY.xattr."
given = {"f": {"user.a": "one", "user.empty": "", "trusted.t": "T", "security.other": "S"},
         "d": {"user.dir": "D"}, "plain": {}}
kept = {name: dict(attrs) for name, attrs in given.items()}
given["f"]["security.capability"] = "\1\0\0\2\0\2\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
given["f"]["system.posix_acl_access"] = "x"
given["link"] = {"user.not_for_links": "x"}
kept["link"] = {}

def pack(path, entries):
    with tarfile.open(path, "w:gz", format=tarfile.PAX_FORMAT) as tar:
        for name, attrs in entries.items():
            info = tarfile.TarInfo(name)
            info.pax_headers = {P + key: value for key, value in attrs.items()}
            info.type = {"d": tarfile.DIRTYPE, "link": tarfile.SYMTYPE}.get(name, tarfile.REGTYPE)
            info.linkname = "f" if name == "link" else ""
            data = b"" if name in ("d", "link") else b"data"
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))

def run(tool, *args):
    subprocess.run([f"{tmp}/{tool}", *args], check=True, stdout=subprocess.DEVNULL)

def tables(root):
    with sqlite3.connect(f"{tmp}/{root}/meta.db") as db:
        return {row[0] for row in db.execute("select name from sqlite_master where type in ('table', 'trigger')")}

pack(f"{tmp}/none.tar.gz", {"f": {}, "d": {}})
run("fakefsify", f"{tmp}/none.tar.gz", f"{tmp}/none")
assert tables("none") == {"meta", "stats", "paths"}, tables("none")
run("unfakefsify", f"{tmp}/none", f"{tmp}/none-out.tar.gz")

pack(f"{tmp}/in.tar.gz", given)
run("fakefsify", f"{tmp}/in.tar.gz", f"{tmp}/fake")
assert "xattrs_cleanup" in tables("fake")
run("unfakefsify", f"{tmp}/fake", f"{tmp}/out.tar.gz")
found = {}
with tarfile.open(f"{tmp}/out.tar.gz") as tar:
    for info in tar:
        found[info.name.removeprefix("./").strip("/")] = {
            key[len(P):]: value for key, value in info.pax_headers.items() if key.startswith(P)}
found.pop(".", None), found.pop("", None)
assert found == kept, (found, kept)
PY
echo "fakefs-xattr-archive-ok"
