#!/usr/bin/env python3
"""Download the pinned npm tarballs listed in vendor.lock.json and extract the
listed members into vendor/. Nothing from a tarball is executed.

  fetch_vendor.py [--group lane,fixtures,bench] [--cache DIR] [--offline]

Each tarball is downloaded over HTTPS from the npm registry, its size is
limited, and its sha512 digest must equal the integrity value in the lock file
before anything is extracted. Extraction takes regular files only, refuses
absolute paths, '..' components, links and device files, and writes
vendor/<dest>/... . vendor/index.json then records, for every extracted file,
its size and sha256, next to the package name, version, licence, tarball URL
and integrity value: the provenance record that the runner page and the tests
read.
"""
import argparse
import base64
import fnmatch
import hashlib
import io
import json
import os
import shutil
import sys
import tarfile
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
LOCK = os.path.join(HERE, "vendor.lock.json")
VENDOR = os.path.join(HERE, "vendor")
MAX_TARBALL = 64 << 20


def integrity_ok(data, integrity):
    algo, _, expected = integrity.partition("-")
    if algo != "sha512":
        raise SystemExit("unsupported integrity algorithm: " + algo)
    return base64.b64encode(hashlib.sha512(data).digest()).decode() == expected


def download(pkg, cache):
    name = pkg["tarball"].rsplit("/", 1)[1]
    cached = os.path.join(cache, name) if cache else None
    if cached and os.path.exists(cached):
        with open(cached, "rb") as f:
            data = f.read()
        if integrity_ok(data, pkg["integrity"]):
            return data, "cache"
    if not pkg["tarball"].startswith("https://registry.npmjs.org/"):
        raise SystemExit("refusing a tarball outside the npm registry: " + pkg["tarball"])
    request = urllib.request.Request(pkg["tarball"], headers={"User-Agent": "termios-wasm-lane-fetch"})
    with urllib.request.urlopen(request, timeout=120) as response:
        data = response.read(MAX_TARBALL + 1)
    if len(data) > MAX_TARBALL:
        raise SystemExit(pkg["id"] + ": tarball larger than the limit")
    if not integrity_ok(data, pkg["integrity"]):
        raise SystemExit(pkg["id"] + ": sha512 integrity mismatch, refusing to extract")
    if cached:
        os.makedirs(cache, exist_ok=True)
        with open(cached + ".tmp", "wb") as f:
            f.write(data)
        os.replace(cached + ".tmp", cached)
    return data, "registry"


def wanted(member, patterns):
    for pattern in patterns:
        if pattern.endswith("/**"):
            if member.startswith(pattern[:-2]):
                return True
        elif "/" in pattern and fnmatch.fnmatchcase(member, pattern) and \
                member.count("/") == pattern.count("/"):
            return True
    return False


def extract(pkg, data):
    dest = os.path.join(VENDOR, pkg["dest"])
    if os.path.exists(dest):
        shutil.rmtree(dest)
    files = []
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for member in archive.getmembers():
            parts = member.name.split("/")
            if parts and parts[0] == pkg.get("root", "package"):
                parts[0] = "package"
            name = "/".join(parts)
            if member.name.startswith("/") or ".." in parts or parts[0] != "package":
                raise SystemExit(pkg["id"] + ": unsafe member name " + repr(name))
            if member.isdir() or not wanted(name, pkg["extract"]):
                continue
            if not member.isfile():
                raise SystemExit(pkg["id"] + ": refusing non-regular member " + repr(name))
            content = archive.extractfile(member).read()
            relative = "/".join(parts[1:])
            target = os.path.join(dest, *parts[1:])
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with open(target, "wb") as f:
                f.write(content)
            # Never executable: the tests call interpreters on these files.
            os.chmod(target, 0o644)
            files.append({"path": relative, "size": len(content),
                          "sha256": hashlib.sha256(content).hexdigest()})
    files.sort(key=lambda f: f["path"])
    for pattern in pkg["extract"]:
        if not pattern.endswith("/**") and "*" not in pattern and \
                not any(f["path"] == pattern.split("/", 1)[1] for f in files):
            raise SystemExit(pkg["id"] + ": expected member missing: " + pattern)
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--group", default="lane,fixtures")
    parser.add_argument("--cache", default=os.environ.get("WASM_LANE_CACHE"))
    args = parser.parse_args()
    groups = set(args.group.split(","))
    with open(LOCK) as f:
        lock = json.load(f)
    index_path = os.path.join(VENDOR, "index.json")
    index = {"packages": {}}
    if os.path.exists(index_path):
        with open(index_path) as f:
            index = json.load(f)
    for pkg in lock["packages"]:
        if pkg["group"] not in groups:
            continue
        data, source = download(pkg, args.cache)
        files = extract(pkg, data)
        index["packages"][pkg["id"]] = {
            key: pkg[key] for key in
            ("name", "version", "published", "license", "tarball", "integrity", "dest", "group")}
        index["packages"][pkg["id"]]["tarball_sha256"] = hashlib.sha256(data).hexdigest()
        index["packages"][pkg["id"]]["files"] = files
        print("%-18s %-10s %3d files  sha512 verified (%s)" % (pkg["id"], pkg["version"], len(files), source))
    os.makedirs(VENDOR, exist_ok=True)
    with open(index_path + ".tmp", "w") as f:
        json.dump(index, f, indent=1, sort_keys=True)
    os.replace(index_path + ".tmp", index_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
