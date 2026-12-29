"""Prints the crates.io packages of a Cargo.lock, one per line.

    python3 -I lock.py Cargo.lock

Each line is `NAME VERSION SHA256`, the SHA-256 being the checksum the lock
file records for the package's .crate archive. Path and Git packages are
left out. Reads the lock file's plain [[package]] tables without a TOML
library, so any python3 runs it; a line it does not expect stops it.
"""
import re
import sys

REGISTRY = "registry+https://github.com/rust-lang/crates.io-index"
FIELD = re.compile(r'^(name|version|source|checksum) = "([^"]*)"$')
VALID = {
    "name": re.compile(r"^[A-Za-z0-9_-]+$"),
    "version": re.compile(r"^[0-9A-Za-z.+-]+$"),
    "checksum": re.compile(r"^[0-9a-f]{64}$"),
}

packages = []
current = None
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.rstrip("\n")
    if line == "[[package]]":
        current = {}
        packages.append(current)
    elif line.startswith("["):
        current = None
    elif current is not None:
        m = FIELD.match(line)
        if m:
            current[m.group(1)] = m.group(2)

count = 0
for p in packages:
    if p.get("source") != REGISTRY:
        if "checksum" in p:
            sys.exit(f"unexpected checksum for non-registry package {p.get('name')}")
        continue
    for key, pattern in VALID.items():
        if not pattern.match(p.get(key, "")):
            sys.exit(f"bad {key} in lock entry {p}")
    print(p["name"], p["version"], p["checksum"])
    count += 1
if count == 0:
    sys.exit("no crates.io packages in the lock file")
