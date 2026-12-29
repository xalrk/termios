"""Zip a Payload directory into an .ipa. Python standard library only.

Usage: make_ipa.py PAYLOAD_DIR OUT.ipa

Entries are sorted and carry a fixed timestamp, so the same input gives the
same archive. Executable bits are kept; symbolic links are rejected.
"""

import os
import stat
import sys
import zipfile

FIXED_TIME = (1980, 1, 1, 0, 0, 0)


def make_ipa(payload, out):
    payload = os.path.abspath(payload)
    if os.path.basename(payload) != "Payload" or not os.path.isdir(payload):
        raise ValueError(f"expected a directory named Payload: {payload}")
    base = os.path.dirname(payload)
    entries = []
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for root, dirs, files in os.walk(payload):
            dirs.sort()
            for name in sorted(dirs) + sorted(files):
                path = os.path.join(root, name)
                arcname = os.path.relpath(path, base).replace(os.sep, "/")
                mode = os.lstat(path).st_mode
                if stat.S_ISLNK(mode):
                    raise ValueError(f"symbolic links are not supported: {arcname}")
                if stat.S_ISDIR(mode):
                    info = zipfile.ZipInfo(arcname + "/", FIXED_TIME)
                    info.external_attr = ((stat.S_IFDIR | 0o755) << 16) | 0x10
                    archive.writestr(info, b"")
                elif stat.S_ISREG(mode):
                    info = zipfile.ZipInfo(arcname, FIXED_TIME)
                    permissions = 0o755 if mode & 0o111 else 0o644
                    info.external_attr = (stat.S_IFREG | permissions) << 16
                    info.compress_type = zipfile.ZIP_DEFLATED
                    with open(path, "rb") as handle:
                        archive.writestr(info, handle.read())
                else:
                    continue
                entries.append(arcname)
    return entries


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 2:
        print(__doc__.strip().split("\n")[2], file=sys.stderr)
        return 2
    try:
        make_ipa(argv[0], argv[1])
    except (OSError, ValueError) as error:
        print(f"make_ipa: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
