#!/usr/bin/env python3
"""Attribute interpreted guest instructions to guest library functions.

Input: block profiles written by a gadget build compiled with
DISABLE_BLOCK_CHAINING and DISABLE_RET_CACHE and run with ISH_BLOCK_PROF_FILE
(asbestos/asbestos.c). Every block entry then passes the C dispatcher, so each
line "<module> <file offset> <instructions> <entries>" gives the exact number
of guest instructions executed in that block. Offsets are resolved against the
same files in a native copy of the guest root using ELF symbol tables
(.symtab when present, else .dynsym with sizes) and .eh_frame_hdr function
starts for unnamed functions.

Usage: attribute.py --root NATIVE_ROOT --out DIR PROFILE... (name=path pairs)
Writes DIR/attribution.json and DIR/attribution.md.
"""
import argparse
import bisect
import collections
import json
import os
import re
import struct

# Functions a native thunk could replace, by group. Names are exported
# symbols of the guest's own libraries; matching is on the symbol name.
THUNK_GROUPS = [
    ("libc string/memory", re.compile(
        r"^(memcpy|memmove|memset|memcmp|bcmp|memchr|memrchr|memmem|strlen|strnlen|strcmp|strncmp|strcasecmp|"
        r"strncasecmp|strchr|strchrnul|strrchr|strcpy|stpcpy|strncpy|stpncpy|strstr|strspn|strcspn|strpbrk|"
        r"wmemcpy|wmemset|wcslen|__memcpy_fwd|__stpcpy|__strchrnul|__memrchr)$")),
    ("zlib", re.compile(r"^(inflate\w*|deflate\w*|crc32\w*|adler32\w*|compress\w*|uncompress\w*|"
                        r"_tr_\w+|longest_match|fill_window|inflate_fast|updatewindow)$")),
    ("zstd", re.compile(r"^(ZSTD_\w+|HUF_\w+|FSE_\w+|XXH\w+)$")),
    ("crypto", re.compile(r"^(SHA\d*\w*|sha\d+\w*|MD5\w*|md5\w*|AES_\w+|aes_\w+|gcm_\w+|CRYPTO_gcm\w*|"
                          r"ChaCha20\w*|chacha20\w*|Poly1305\w*|poly1305\w*|EVP_\w*(Cipher|Digest)\w*|"
                          r"bn_\w+|BN_\w+|ecp_nistz256\w*|x25519\w*|ossl_\w*(sha|aes|gcm|chacha|poly)\w*)$")),
    ("sqlite", re.compile(r"^sqlite3\w*$")),
    ("libc malloc", re.compile(r"^(malloc|free|calloc|realloc|__libc_malloc\w*|__libc_free|__malloc_\w+|"
                               r"alloc_slot|enframe|get_meta|__malloc_donate|aligned_alloc|posix_memalign)$")),
]
MODULE_GROUPS = [
    ("libc string/memory", None), ("zlib", re.compile(r"/libz\.so")),
    ("zstd", re.compile(r"/libzstd\.so")), ("crypto", re.compile(r"/lib(crypto|ssl)\.so")),
    ("sqlite", re.compile(r"/libsqlite3\.so")),
]


class Elf:
    def __init__(self, path):
        self.path = path
        self.loads = []
        self.syms = []  # (vaddr, size, name)
        self.starts = []
        with open(path, "rb") as f:
            data = f.read()
        if data[:4] != b"\x7fELF" or data[4] != 2:
            raise ValueError("not ELF64")
        (shoff,) = struct.unpack_from("<Q", data, 0x28)
        (phoff,) = struct.unpack_from("<Q", data, 0x20)
        phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<HHHHH", data, 0x36)
        for i in range(phnum):
            p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
            if p_type == 1:
                self.loads.append((p_offset, p_vaddr, p_filesz))
        secs = []
        for i in range(shnum):
            name, typ, _, addr, off, size, link, _, _, entsize = struct.unpack_from(
                "<IIQQQQIIQQ", data, shoff + i * shentsize)
            secs.append((name, typ, addr, off, size, link, entsize))
        shstr = secs[shstrndx][3] if shstrndx < len(secs) else 0

        def secname(s):
            end = data.index(b"\0", shstr + s[0])
            return data[shstr + s[0]:end].decode("latin-1")
        have_symtab = any(s[1] == 2 for s in secs)
        for s in secs:
            if s[1] in (2, 11) and (s[1] == 2 or not have_symtab or True):
                strtab = secs[s[5]]
                for j in range(s[4] // 24):
                    st_name, st_info, _, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, s[3] + j * 24)
                    if (st_info & 0xf) != 2 or st_shndx == 0 or st_value == 0:
                        continue
                    end = data.index(b"\0", strtab[3] + st_name)
                    self.syms.append((st_value, st_size, data[strtab[3] + st_name:end].decode("latin-1")))
            if secname(s) == ".eh_frame_hdr":
                self._eh_frame_hdr(data, s[3], s[2])
        best = {}
        for v, sz, n in self.syms:
            if v not in best or (len(n) < len(best[v][1]) and sz) or (best[v][0] == 0 and sz):
                best[v] = (sz, n)
        self.syms = sorted((v, sz, n) for v, (sz, n) in best.items())
        self.sym_addrs = [s[0] for s in self.syms]
        self.starts = sorted(set(self.starts))

    def _eh_frame_hdr(self, data, off, vaddr):
        version, ptr_enc, count_enc, table_enc = data[off:off + 4]
        if version != 1 or table_enc != 0x3b:
            return
        pos = off + 4
        pos += 4 if (ptr_enc & 0x0f) in (0x03, 0x0b) else 8
        if (count_enc & 0x0f) == 0x03:
            (count,) = struct.unpack_from("<I", data, pos)
            pos += 4
        else:
            return
        for i in range(count):
            (initial, _) = struct.unpack_from("<ii", data, pos + i * 8)
            self.starts.append(vaddr + initial)

    def vaddr(self, off):
        for p_offset, p_vaddr, p_filesz in self.loads:
            if p_offset <= off < p_offset + p_filesz:
                return off - p_offset + p_vaddr
        return None

    def name(self, va):
        """Exported or local symbol covering va; otherwise the unwind-table
        function start (fn@ADDR); otherwise code after the nearest symbol."""
        i = bisect.bisect_right(self.sym_addrs, va) - 1
        if i >= 0:
            v, sz, n = self.syms[i]
            if (sz and v <= va < v + sz) or (not sz and va == v):
                return n
        j = bisect.bisect_right(self.starts, va) - 1
        start = self.starts[j] if j >= 0 else None
        if start is not None and (i < 0 or start >= self.syms[i][0]):
            return f"fn@{start:#x}"
        if i >= 0:
            return f"unnamed after {self.syms[i][2]}"
        return "?"


def resolve_in_root(root, path, depth=0):
    """Resolve a guest path inside root, following symlinks as the guest would."""
    parts = [p for p in path.split("/") if p not in ("", ".")]
    cur = ""
    for i, part in enumerate(parts):
        if part == "..":
            cur = os.path.dirname(cur)
            continue
        nxt = f"{cur}/{part}"
        host = os.path.join(root, nxt.lstrip("/"))
        if os.path.islink(host) and depth < 16:
            target = os.readlink(host)
            base = target if target.startswith("/") else f"{cur}/{target}"
            rest = "/".join(parts[i + 1:])
            return resolve_in_root(root, f"{base}/{rest}" if rest else base, depth + 1)
        cur = nxt
    return os.path.join(root, cur.lstrip("/"))


def group_of(module, func):
    for g, rx in THUNK_GROUPS:
        if rx.match(func):
            if g == "libc string/memory" and "musl" not in module and "libc" not in module:
                continue  # a program's private strlen is not the libc one
            return g
    for g, rx in MODULE_GROUPS:
        if rx is not None and rx.search(module):
            return g
    return None


def load_profile(path):
    rows = []
    with open(path) as f:
        for line in f:
            if line.startswith("#"):
                continue
            p = line.split()
            if len(p) == 4:
                rows.append((p[0], int(p[1], 16), int(p[2]), int(p[3])))
            elif len(p) == 3:
                rows.append(("[anon]", int(p[0], 16), int(p[1]), int(p[2])))
    return rows


def attribute(rows, root, cache):
    funcs = collections.Counter()
    modules = collections.Counter()
    groups = collections.Counter()
    total = 0
    for module, off, insns, count in rows:
        weight = insns * count
        total += weight
        mname = module
        func = "?"
        if module != "[anon]":
            if module not in cache:
                real = resolve_in_root(root, module)
                try:
                    cache[module] = (Elf(real), "/" + os.path.relpath(real, root))
                except (OSError, ValueError, struct.error):
                    cache[module] = (None, module)
            elf, mname = cache[module]
            if elf is not None:
                va = elf.vaddr(off)
                func = elf.name(va) if va is not None else "?"
        modules[mname] += weight
        key = f"{os.path.basename(mname)}:{func}"
        funcs[key] += weight
        g = group_of(mname, func)
        if g:
            groups[g] += weight
    return total, funcs, modules, groups


def amdahl(f, r):
    rest = (1.0 - f) + (f / r if r else 0.0)
    return 1.0 / rest if rest > 0 else float("inf")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--ratio", type=float, default=40.0,
                    help="assumed interpreted/native cost ratio of the replaced functions")
    ap.add_argument("profiles", nargs="+", help="name=path")
    args = ap.parse_args()
    cache = {}
    result = {}
    md = ["# Guest function attribution", "",
          "Share of interpreted guest instructions (exact counts from a no-chain gadget build). "
          f"Amdahl columns assume the group runs at native speed (r=inf) or {args.ratio:.0f}x faster (r).", ""]
    for spec in args.profiles:
        name, path = spec.split("=", 1)
        if not os.path.exists(path):
            continue
        rows = load_profile(path)
        total, funcs, modules, groups = attribute(rows, args.root, cache)
        if not total:
            continue
        top = [(k, round(100.0 * v / total, 2)) for k, v in funcs.most_common(40)]
        mods = [(k, round(100.0 * v / total, 2)) for k, v in modules.most_common(12)]
        grp = {g: round(100.0 * v / total, 2) for g, v in groups.most_common()}
        thunkable = sum(v for g, v in groups.items() if g != "libc malloc") / total
        topn = {}
        for n in (5, 10, 20):
            f = sum(v for k, v in funcs.most_common(n)) / total
            topn[n] = {"share_pct": round(100 * f, 1), "speedup_inf": round(amdahl(f, 0), 2),
                       "speedup_r": round(amdahl(f, args.ratio), 2)}
        result[name] = {"guest_instructions": total, "blocks": len(rows), "top_functions_pct": top,
                        "modules_pct": mods, "groups_pct": grp,
                        "thunkable_pct": round(100 * thunkable, 2),
                        "thunkable_speedup_inf": round(amdahl(thunkable, 0), 3),
                        "thunkable_speedup_r": round(amdahl(thunkable, args.ratio), 3),
                        "top_n_any_function": topn}
        md += [f"## {name}", "", f"Guest instructions: {total:,}; blocks: {len(rows):,}", "",
               "Modules: " + ", ".join(f"`{os.path.basename(k)}` {v:.1f}%" for k, v in mods), "",
               "Thunk groups: " + (", ".join(f"{g} {v:.1f}%" for g, v in grp.items()) or "none") +
               f"; replaceable total {100 * thunkable:.1f}% -> at most {amdahl(thunkable, 0):.2f}x "
               f"(r={args.ratio:.0f}: {amdahl(thunkable, args.ratio):.2f}x)", "",
               "Any top-N functions at native speed: " + ", ".join(
                   f"top {n} = {d['share_pct']}% -> {d['speedup_inf']}x" for n, d in topn.items()), "",
               "| # | Function | % |", "|---:|---|---:|"]
        md += [f"| {i + 1} | `{k}` | {v:.2f} |" for i, (k, v) in enumerate(top[:25])]
        md.append("")
    os.makedirs(args.out, exist_ok=True)
    with open(os.path.join(args.out, "attribution.json"), "w") as f:
        json.dump(result, f, indent=1)
    with open(os.path.join(args.out, "attribution.md"), "w") as f:
        f.write("\n".join(md) + "\n")
    print("\n".join(md))


if __name__ == "__main__":
    main()
