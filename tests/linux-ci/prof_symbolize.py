#!/usr/bin/env python3
"""Attribute an emulator dispatch profile (ISH_BLOCK_PROF_FILE) to guest functions.

  prof_symbolize.py PROFILE [--map GUEST_PATH=HOST_FILE ...] [--top N]

Each profile line is "module file_offset insns count" for code in a mapped
file, or "address insns count" for anonymous memory (for example code that a
JIT compiler in the guest generated). Executed instructions are estimated as
insns * count per block. File offsets are turned into virtual addresses with
the ELF program headers and matched against the symbol table (nm). Prints
totals per module and the top functions as Markdown. Standard library only,
plus nm from binutils.
"""

import argparse
import bisect
import collections
import struct
import subprocess


def load_segments(path):
    with open(path, "rb") as f:
        head = f.read(64)
        if head[:4] != b"\x7fELF" or head[4] != 2:
            return []
        phoff = struct.unpack_from("<Q", head, 32)[0]
        phentsize, phnum = struct.unpack_from("<HH", head, 54)
        segs = []
        for i in range(phnum):
            f.seek(phoff + i * phentsize)
            ph = f.read(56)
            ptype, _flags, off, vaddr, _paddr, filesz = struct.unpack_from("<IIQQQQ", ph, 0)
            if ptype == 1:  # PT_LOAD
                segs.append((off, off + filesz, vaddr))
        return segs


def load_symbols(path):
    out = subprocess.run(["nm", "-n", "--defined-only", "-C", path], capture_output=True, text=True)
    addrs, names = [], []
    for line in out.stdout.splitlines():
        parts = line.split(" ", 2)
        if len(parts) == 3 and parts[1].lower() in ("t", "w"):
            try:
                addrs.append(int(parts[0], 16))
            except ValueError:
                continue
            names.append(parts[2])
    return addrs, names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("--map", action="append", default=[], help="GUEST_PATH=HOST_FILE")
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()
    hosts = dict(m.split("=", 1) for m in args.map)
    per_module = collections.Counter()
    per_func = collections.Counter()
    blocks = 0
    resolvers = {}
    with open(args.profile) as f:
        header = f.readline().strip()
        for line in f:
            parts = line.split()
            if len(parts) == 4:
                module, off, insns, count = parts[0], int(parts[1], 16), int(parts[2]), int(parts[3])
            elif len(parts) == 3:
                module, off, insns, count = "[anonymous memory]", int(parts[0], 16), int(parts[1]), int(parts[2])
            else:
                continue
            weight = insns * count
            blocks += 1
            per_module[module] += weight
            name = None
            if module in hosts:
                if module not in resolvers:
                    resolvers[module] = (load_segments(hosts[module]), load_symbols(hosts[module]))
                segs, (addrs, names) = resolvers[module]
                vaddr = next((v + off - s for s, e, v in segs if s <= off < e), None)
                if vaddr is not None and addrs:
                    i = bisect.bisect_right(addrs, vaddr) - 1
                    if i >= 0:
                        name = names[i]
            if name is None:
                name = "(no symbol)" if module in hosts else ""
            per_func[(module, name)] += weight
    total = sum(per_module.values()) or 1
    print(f"Profile: {header}; {blocks} distinct blocks; {total:,} instructions (estimated)\n")
    print("| Module | Share | Instructions |")
    print("|---|---:|---:|")
    for module, w in per_module.most_common():
        print(f"| {module} | {100 * w / total:.1f}% | {w:,} |")
    print()
    print(f"| Function (top {args.top}) | Module | Share |")
    print("|---|---|---:|")
    for (module, name), w in per_func.most_common(args.top):
        label = (name or "(whole module)").replace("|", "\\|")[:120]
        print(f"| `{label}` | {module.rsplit('/', 1)[-1]} | {100 * w / total:.2f}% |")


if __name__ == "__main__":
    main()
