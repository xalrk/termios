"""Prints the crates a build compiles, from `cargo metadata --filter-platform`.

    python3 -I crates.py METADATA.json

Starts at the workspace root package and follows normal and build
dependencies (not dev dependencies), as `cargo build --bin` does. Marks
crates with a build script (build.rs, run on the build machine), proc macros
(also run on the build machine) and crates that build C code through the
`cc` crate.
"""
import json
import sys

meta = json.load(open(sys.argv[1]))
packages = {p["id"]: p for p in meta["packages"]}
nodes = {n["id"]: n for n in meta["resolve"]["nodes"]}
root = meta["resolve"]["root"]

seen = set()
stack = [root]
while stack:
    pid = stack.pop()
    if pid in seen:
        continue
    seen.add(pid)
    for dep in nodes[pid]["deps"]:
        kinds = {k["kind"] for k in dep["dep_kinds"]}
        if kinds & {None, "build"}:
            stack.append(dep["pkg"])

rows = []
for pid in seen:
    p = packages[pid]
    kinds = {k for t in p["targets"] for k in t["kind"]}
    notes = []
    if "custom-build" in kinds:
        notes.append("build script")
    if "proc-macro" in kinds:
        notes.append("proc macro")
    dep_names = {packages[d["pkg"]]["name"] for d in nodes[pid]["deps"]}
    if "cc" in dep_names:
        notes.append("compiles C (cc)")
    source = "path" if p.get("source") is None else p["source"].split("+")[0]
    rows.append((p["name"], p["version"], source, ", ".join(notes)))

rows.sort()
print(f"crates compiled: {len(rows)}")
for name, version, source, notes in rows:
    print(f"  {name} {version} [{source}]" + (f"  ({notes})" if notes else ""))
special = [r for r in rows if r[3]]
print(f"with build scripts, proc macros or C: {len(special)}")
for name, version, _, notes in special:
    print(f"  {name} {version}: {notes}")
