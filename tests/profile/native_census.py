#!/usr/bin/env python3
"""Census of the AArch64 Linux code that native execution on iOS would rewrite.

Subcommands:
  scan LABEL ELF OUT.json     ELF facts plus a pass over `objdump -d`: svc,
                              TPIDR_EL0 accesses, x18/w18 users, system
                              registers, cache maintenance, PAC/BTI, LSE,
                              SVE/SME and data in code.
  trace STRACE_LOG OUT.json   mmap/mprotect summary of `strace -f` output.
  maps MAPS OUT.json          summary of a /proc/PID/maps snapshot.
  summary DIR                 Markdown tables from the JSON files in DIR.

Only the Python 3 standard library and binutils' objdump are used.
"""

import collections
import hashlib
import json
import os
import re
import struct
import subprocess
import sys

PT_LOAD, PT_DYNAMIC, PT_INTERP, PT_TLS = 1, 2, 3, 7
PT_GNU_STACK, PT_GNU_RELRO, PT_GNU_PROPERTY = 0x6474E551, 0x6474E552, 0x6474E553
DT_NEEDED, DT_TEXTREL, DT_FLAGS, DT_RELR, DT_FLAGS_1 = 1, 22, 30, 36, 0x6FFFFFFB
SHF_EXECINSTR = 4
LOW4G = 1 << 32


def elf_facts(path):
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise SystemExit(f"{path}: not a little-endian ELF64 file")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<HHHHH", data, 54)
    phdrs = [struct.unpack_from("<IIQQQQQQ", data, e_phoff + i * phentsize) for i in range(phnum)]
    loads = [p for p in phdrs if p[0] == PT_LOAD]
    facts = {
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "e_type": {2: "ET_EXEC", 3: "ET_DYN"}.get(e_type, str(e_type)),
        "machine": e_machine,
        "interp": None,
        "pt_load": len(loads),
        "load_align": sorted({p[7] for p in loads}),
        "load_min_vaddr": min((p[3] for p in loads), default=0),
        "load_segments": [{"flags": "".join(c for c, b in (("R", 4), ("W", 2), ("X", 1)) if p[1] & b),
                           "vaddr": p[3], "memsz": p[6], "align": p[7]} for p in loads],
        "tls_memsz": sum(p[6] for p in phdrs if p[0] == PT_TLS),
        "tls_align": max((p[7] for p in phdrs if p[0] == PT_TLS), default=0),
        "gnu_stack": None,
        "relro": any(p[0] == PT_GNU_RELRO for p in phdrs),
        "relr": False, "textrel": False, "pie_flag": False, "needed": [],
        "gnu_property_aarch64": None,
    }
    for p in phdrs:
        if p[0] == PT_INTERP:
            facts["interp"] = data[p[2]:p[2] + p[5]].rstrip(b"\0").decode()
        if p[0] == PT_GNU_STACK:
            facts["gnu_stack"] = "".join(c for c, b in (("R", 4), ("W", 2), ("X", 1)) if p[1] & b)
        if p[0] == PT_GNU_PROPERTY:
            off, end = p[2], p[2] + p[5]
            while off + 16 <= end:
                namesz, descsz, ntype = struct.unpack_from("<III", data, off)
                desc = off + 12 + ((namesz + 3) & ~3)
                d = desc
                while d + 8 <= desc + descsz:
                    pr_type, pr_size = struct.unpack_from("<II", data, d)
                    if pr_type == 0xC0000000 and pr_size >= 4:
                        bits = struct.unpack_from("<I", data, d + 8)[0]
                        facts["gnu_property_aarch64"] = [n for n, b in (("BTI", 1), ("PAC", 2)) if bits & b]
                    d += 8 + ((pr_size + 7) & ~7)
                off = desc + ((descsz + 7) & ~7)
    # Section headers: executable sections, dynamic table, symbols.
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * shentsize) for i in range(shnum)] if e_shoff else []
    shstr = sections[shstrndx] if sections else None

    def name_at(table_off, off):
        end = data.index(b"\0", table_off + off)
        return data[table_off + off:end].decode(errors="replace")

    named = [(name_at(shstr[4], s[0]) if shstr else "", s) for s in sections]
    facts["exec_sections"] = {n: s[5] for n, s in named if s[2] & SHF_EXECINSTR}
    facts["code_bytes"] = sum(facts["exec_sections"].values())
    dyn = next((p for p in phdrs if p[0] == PT_DYNAMIC), None)
    dynstr_off = None
    if dyn:
        entries = []
        for off in range(dyn[2], dyn[2] + dyn[5], 16):
            tag, val = struct.unpack_from("<qQ", data, off)
            if tag == 0:
                break
            entries.append((tag, val))
        tags = dict(entries)
        facts["relr"] = DT_RELR in tags
        facts["textrel"] = DT_TEXTREL in tags or bool(tags.get(DT_FLAGS, 0) & 4)
        facts["pie_flag"] = bool(tags.get(DT_FLAGS_1, 0) & 0x08000000)
        dynstr = next((s for n, s in named if n == ".dynstr"), None)
        if dynstr:
            dynstr_off = dynstr[4]
            facts["needed"] = [name_at(dynstr_off, v) for t, v in entries if t == DT_NEEDED]
    facts["static"] = facts["interp"] is None and not facts["needed"]
    # Symbols: function count and mapping symbols ($d/$x) per executable section.
    funcs, mapping, page_syms = set(), collections.defaultdict(list), set()
    have_symtab = False
    for n, s in named:
        if s[1] not in (2, 11):  # SHT_SYMTAB, SHT_DYNSYM
            continue
        have_symtab |= s[1] == 2
        strtab = sections[s[6]][4]
        for off in range(s[4], s[4] + s[5], 24):
            st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, off)
            if not st_name:
                continue
            sym = name_at(strtab, st_name)
            if st_info & 0xF == 2 and st_value:
                funcs.add(st_value)
            if sym[:2] in ("$d", "$x") and (len(sym) == 2 or sym[2] == "."):
                if 0 < st_shndx < len(sections):
                    mapping[st_shndx].append((st_value, sym[1]))
            if re.search(r"page_?size|PageSize|pageSize|PAGE_SIZE", sym):
                page_syms.add(sym)
    facts["has_symtab"] = have_symtab
    facts["function_symbols"] = len(funcs)
    facts["page_size_symbols"] = sorted(page_syms)[:40]
    facts["page_size_symbol_count"] = len(page_syms)
    data_bytes = 0
    for idx, marks in mapping.items():
        sec = sections[idx]
        if not sec[2] & SHF_EXECINSTR:
            continue
        marks.sort()
        for i, (addr, kind) in enumerate(marks):
            end = marks[i + 1][0] if i + 1 < len(marks) else sec[3] + sec[5]
            if kind == "d":
                data_bytes += max(0, end - addr)
    facts["mapping_symbol_data_bytes"] = data_bytes if mapping else None
    strings = collections.Counter(m.group(0).decode(errors="replace") for m in re.finditer(
        rb"[ -~]{0,48}(?:page[ _-]?size|PAGE_SIZE|pagesize)[ -~]{0,48}", data, re.I))
    facts["page_size_strings"] = [s for s, _ in strings.most_common(25)]
    return facts


LINE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
FUNC = re.compile(r"^([0-9a-f]+) <(.*)>:$")
X18 = re.compile(r"\b[xw]18\b")
TEMPS = re.compile(r"\b[xw](9|1[0-7])\b")
LSE = re.compile(r"^(?:(?:ld|st)(?:add|clr|eor|set|smax|smin|umax|umin)|swp|cas)(?:a|al|l)?[bh]?$|^casp(?:a|al|l)?$")
EXCL = re.compile(r"^(?:ld|st)l?a?x[rp][bh]?$")
PAC = re.compile(r"^(?:pac|aut|xpac|retaa|retab|braa|brab|blraa|blrab|ldraa|ldrab|eretaa|eretab)")
SVE_OPS = re.compile(r"\bz\d{1,2}\.[bhsdq]\b|\bp\d{1,2}/[zm]\b|\bp\d{1,2}\.[bhsd]\b|\bza\b|\bzt0\b")
SVE_MN = {"rdvl", "addvl", "addpl", "cntb", "cnth", "cntw", "cntd", "ptrue", "ptrues", "whilelo",
          "whilelt", "setffr", "rdffr", "smstart", "smstop", "rdsvl", "addsvl"}
ID_REG = re.compile(r"^(?:midr|mpidr|revidr|aidr|clidr|csselr|ccsidr2?|id_\w+)_el1$|^s3_0_c0_")
REG_TOKEN = re.compile(r"\b[xw](?:[0-9]|[12][0-9]|30)\b|\bsp\b|\bwsp\b|\bxzr\b|\bwzr\b")
IMM = re.compile(r"#-?(?:0x[0-9a-f]+|\d+)")


def split_ops(ops):
    out, depth, cur = [], 0, ""
    for ch in ops:
        if ch in "[{":
            depth += 1
        elif ch in "]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def x18_role(mn, ops):
    """Return (class, wrote, read) for an instruction mentioning x18/w18."""
    parts = split_ops(ops)
    mem = next((p for p in parts if p.startswith("[")), None)
    base18 = bool(mem and re.match(r"\[[xw]18\b", mem))
    regs = [p for p in parts if not p.startswith("[")]
    data18 = [i for i, p in enumerate(regs) if X18.fullmatch(p)]
    is_store = mn.startswith("st") and not EXCL.match(mn)
    is_load = mn.startswith("ld") or mn.startswith("ldr")
    if base18 and any(r in ("x30", "lr") for r in regs):
        return "shadow_call_stack", base18 and ("!" in ops or "]," in ops), True
    if mem and not base18 and data18 and (is_store or is_load) and re.match(r"\[(sp|x29)\b", mem):
        return "spill_to_stack", is_load, is_store
    wrote = read = False
    if base18:
        read = True
        wrote = "!" in ops or bool(re.search(r"\],\s*#", ops))
    if data18:
        if mn in ("cmp", "cmn", "tst", "cbz", "cbnz", "tbz", "tbnz", "br", "blr", "ret", "msr", "ccmp", "ccmn") \
                or mn.startswith("b.") or is_store and not EXCL.match(mn):
            read = True
        elif mn.startswith("ldp") or mn.startswith("ldnp"):
            wrote |= any(i < 2 for i in data18)
        elif LSE.match(mn) and not mn.startswith("st"):
            wrote |= any(i >= 1 for i in data18)
            read |= 0 in data18
        else:
            wrote |= 0 in data18
            read |= any(i > 0 for i in data18)
    return "general", wrote, read


def shape(mn, ops, tp_reg):
    ops = re.sub(r"\b" + tp_reg + r"\b", "TP", ops)
    ops = REG_TOKEN.sub("R", ops)
    ops = IMM.sub("#i", ops)
    return f"{mn} {ops}".strip()


def scan(label, path, out_path, objdump="objdump"):
    facts = elf_facts(path)
    r = {"label": label, "path": path, "elf": facts}
    c = collections.Counter()
    svc_imm, svc_nums, tp_next = collections.Counter(), collections.Counter(), collections.Counter()
    sysregs, cache_ops, x18_mn = collections.Counter(), collections.Counter(), collections.Counter()
    fn_svc, fn_tp, fn_x18 = collections.Counter(), collections.Counter(), collections.Counter()
    svc_addrs, x18_fns, fn_count = [], set(), 0
    func, recent, pending_tp = "?", collections.deque(maxlen=8), None
    region_x18, region_temps = 0, set()

    def close_region():
        # x18 is call-clobbered on Linux, so in a region that never names one
        # of x9-x15 (or x16/x17) every x18 use can take that register instead.
        if not region_x18:
            return
        free = {9, 10, 11, 12, 13, 14, 15} - region_temps
        kind = "x9_15" if free else "x16_17" if {16, 17} - region_temps else "none"
        c["x18_rename_" + kind] += region_x18
        c["x18_rename_fns_" + kind] += 1
    proc = subprocess.Popen([objdump, "-d", "-C", "--no-show-raw-insn", path],
                            stdout=subprocess.PIPE, text=True, errors="replace", bufsize=1 << 20)
    for line in proc.stdout:
        if line.endswith(">:\n"):
            m = FUNC.match(line.rstrip("\n"))
            if m:
                close_region()
                region_x18, region_temps = 0, set()
                func, fn_count = m.group(2)[:160], fn_count + 1
                recent.clear()
                pending_tp = None
            continue
        m = LINE.match(line)
        if not m:
            continue
        addr, mn, ops = m.group(1), m.group(2), m.group(3)
        ops = ops.split("//")[0].split(";")[0]
        ops = re.sub(r"<[^>]*>", "", ops).strip()
        c["lines"] += 1
        if mn in (".word", ".short", ".byte", ".inst", "<unknown>") or mn.startswith("."):
            c["data_lines"] += 1
            c["data_bytes"] += {".short": 2, ".byte": 1}.get(mn, 4)
            if mn == ".inst" or mn == "<unknown>":
                c["undecodable"] += 1
            continue
        c["insns"] += 1
        if pending_tp:
            tp_next[shape(mn, ops, pending_tp)] += 1
            pending_tp = None
        if mn == "svc":
            c["svc"] += 1
            svc_imm[ops] += 1
            fn_svc[func] += 1
            num = None
            for pmn, pops in reversed(recent):
                if pmn.startswith("b") or pmn in ("ret", "cbz", "cbnz", "tbz", "tbnz"):
                    break
                mm = re.match(r"[xw]8, #(0x[0-9a-f]+|\d+)$", pops)
                if pmn in ("mov", "movz") and mm:
                    num = int(mm.group(1), 0)
                    break
                if re.match(r"[xw]8\b", pops):
                    break
            if num is None:
                c["svc_var_x8"] += 1
            else:
                c["svc_const_x8"] += 1
                svc_nums[num] += 1
            svc_addrs.append(int(addr, 16))
        elif mn in ("mrs", "msr"):
            parts = split_ops(ops)
            reg = (parts[1] if mn == "mrs" else parts[0]).lower() if len(parts) == 2 else "?"
            sysregs[f"{mn} {reg}"] += 1
            if reg == "tpidr_el0":
                c["tpidr_" + mn] += 1
                fn_tp[func] += 1
                if mn == "mrs":
                    pending_tp = parts[0]
            elif ID_REG.match(reg):
                c["id_reg_reads"] += 1
        elif mn in ("dc", "ic", "sys", "sysl", "tlbi", "at"):
            cache_ops[f"{mn} {split_ops(ops)[0] if ops else ''}"] += 1
        elif mn in ("brk", "udf", "hlt", "hvc", "smc", "eret", "wfi", "wfe", "sev", "sevl", "isb",
                    "clrex", "bti", "yield"):
            c[mn] += 1
        if PAC.match(mn):
            c["pac"] += 1
        if LSE.match(mn):
            c["lse_atomic"] += 1
        elif EXCL.match(mn):
            c["exclusive"] += 1
        if mn in SVE_MN or SVE_OPS.search(ops):
            c["sve_sme"] += 1
        for t in TEMPS.findall(ops):
            region_temps.add(int(t))
        if X18.search(ops):
            region_x18 += 1
            kind, wrote, read = x18_role(mn, ops)
            c["x18"] += 1
            c["x18_" + kind] += 1
            c["x18_writes"] += wrote
            c["x18_reads"] += read
            x18_mn[mn] += 1
            fn_x18[func] += 1
            x18_fns.add(func)
        recent.append((mn, ops))
    close_region()
    if proc.wait():
        raise SystemExit(f"objdump failed on {path}")
    code_mb = facts["code_bytes"] / 1e6 or 1
    r.update({
        "counts": dict(c),
        "symbol_regions": fn_count,
        "svc_immediates": dict(svc_imm),
        "svc_numbers": dict(svc_nums.most_common()),
        "svc_functions": fn_svc.most_common(30),
        "svc_functions_total": len(fn_svc),
        "svc_addr_range": [hex(min(svc_addrs)), hex(max(svc_addrs))] if svc_addrs else None,
        "tpidr_next_insn": tp_next.most_common(12),
        "tpidr_functions_total": len(fn_tp),
        "sysregs": dict(sysregs.most_common()),
        "cache_ops": dict(cache_ops.most_common()),
        "x18_mnemonics": x18_mn.most_common(15),
        "x18_functions": fn_x18.most_common(20),
        "x18_function_count": len(x18_fns),
        "x18_max_per_function": max(fn_x18.values(), default=0),
        "x18_per_mb_code": round(c["x18"] / code_mb, 1),
        "x18_share_of_insns": round(c["x18"] / max(c["insns"], 1), 5),
    })
    with open(out_path, "w") as f:
        json.dump(r, f, indent=1)


SYSCALL = re.compile(r"^(?:\d+\s+)?(mmap|mprotect|munmap|mremap|brk|madvise)\((.*)\)\s+=\s+(-?\w+)")


def trace(log, out_path):
    pending, stats = {}, collections.Counter()
    maps, largest, lo, hi = [], 0, None, 0
    for raw in open(log, errors="replace"):
        raw = raw.rstrip("\n")
        pid = raw.split(" ", 1)[0] if raw[:1].isdigit() else ""
        if raw.endswith("<unfinished ...>"):
            pending[pid] = raw[: -len("<unfinished ...>")].rstrip()
            continue
        m = re.match(r"^(\d+\s+)?<\.\.\. \w+ resumed>(.*)$", raw)
        if m:
            raw = pending.pop(m.group(1).strip() if m.group(1) else "", "") + m.group(2)
        m = SYSCALL.match(raw)
        if not m:
            continue
        name, args, ret = m.group(1), split_ops(m.group(2)), m.group(3)
        stats[name] += 1
        if ret.startswith("-"):
            stats[name + "_failed"] += 1
            continue
        prot = args[2] if name in ("mmap",) and len(args) > 2 else args[2] if name == "mprotect" and len(args) > 2 else ""
        if name == "mmap" and len(args) >= 4:
            length, flags = int(args[1], 0), args[3]
            start = int(ret, 16)
            stats["mmap_bytes"] += length
            largest = max(largest, length)
            lo = start if lo is None else min(lo, start)
            hi = max(hi, start + length)
            if args[0] != "NULL":
                hint = int(args[0], 16)
                key = "mmap_fixed" if "MAP_FIXED" in flags else "mmap_hint"
                stats[key] += 1
                if hint < LOW4G:
                    stats[key + "_below_4g"] += 1
            if "MAP_NORESERVE" in flags:
                stats["mmap_noreserve"] += 1
            if start < LOW4G:
                stats["mmap_result_below_4g"] += 1
        if "PROT_EXEC" in prot:
            stats[name + "_exec"] += 1
            if "PROT_WRITE" in prot:
                stats[name + "_write_exec"] += 1
                maps.append(raw[:200])
    out = {"counts": dict(stats), "largest_mmap": largest, "lowest": hex(lo or 0), "highest_end": hex(hi),
           "write_exec_examples": maps[:8]}
    with open(out_path, "w") as f:
        json.dump(out, f, indent=1)


def maps_summary(path, out_path):
    total, largest, lo, hi, rwx, below, n = 0, 0, None, 0, 0, 0, 0
    big = []
    for line in open(path, errors="replace"):
        parts = line.split()
        if not parts or "-" not in parts[0]:
            continue
        a, b = (int(x, 16) for x in parts[0].split("-"))
        n += 1
        size = b - a
        total += size
        largest = max(largest, size)
        lo = a if lo is None else min(lo, a)
        hi = max(hi, b)
        rwx += "rwx" in parts[1]
        below += a < LOW4G
        big.append((size, parts[0], parts[1], parts[5] if len(parts) > 5 else ""))
    big.sort(reverse=True)
    out = {"mappings": n, "total_bytes": total, "largest_bytes": largest, "lowest": hex(lo or 0),
           "highest_end": hex(hi), "rwx_mappings": rwx, "below_4g": below,
           "largest_five": [f"{s / 2**20:.1f} MiB {r} {p} {name}" for s, r, p, name in big[:5]]}
    with open(out_path, "w") as f:
        json.dump(out, f, indent=1)


def mib(n):
    return f"{n / 2**20:.1f}"


def summary(directory):
    scans, traces, mapsd = [], {}, {}
    for name in sorted(os.listdir(directory)):
        if not name.endswith(".json"):
            continue
        d = json.load(open(os.path.join(directory, name)))
        if name.startswith("scan-"):
            scans.append(d)
        elif name.startswith("trace-"):
            traces[name[6:-5]] = d
        elif name.startswith("maps-"):
            mapsd[name[5:-5]] = d
    out = ["## ELF facts", "",
           "| binary | MiB | type | static | interp | PT_LOAD | p_align | TLS B | GNU_STACK | RELR | TEXTREL | BTI/PAC note | code MiB | symtab |",
           "|---|---:|---|---|---|---:|---|---:|---|---|---|---|---:|---|"]
    for s in scans:
        e = s["elf"]
        out.append(f"| {s['label']} | {mib(e['size'])} | {e['e_type']}{' PIE' if e['pie_flag'] else ''} | "
                   f"{'yes' if e['static'] else 'no'} | {e['interp'] or '-'} | {e['pt_load']} | "
                   f"{','.join(hex(a) for a in e['load_align'])} | {e['tls_memsz']} | {e['gnu_stack']} | "
                   f"{'yes' if e['relr'] else 'no'} | {'yes' if e['textrel'] else 'no'} | "
                   f"{'+'.join(e['gnu_property_aarch64'] or []) or '-'} | {mib(e['code_bytes'])} | "
                   f"{'yes' if e['has_symtab'] else 'no'} |")
    out += ["", "## Sites to rewrite", "",
            "| binary | insns | svc | svc const x8 | svc var x8 | mrs tpidr | msr tpidr | x18 sites | x18 /MB | x18 fns / sym regions | x18 max/fn | x18 write | x18 read | x18 spill | x18 SCS | rename x9-15 | rename x16/17 | no free temp |",
            "|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for s in scans:
        c = s["counts"]
        g = c.get
        out.append(f"| {s['label']} | {g('insns', 0)} | {g('svc', 0)} | {g('svc_const_x8', 0)} | {g('svc_var_x8', 0)} | "
                   f"{g('tpidr_mrs', 0)} | {g('tpidr_msr', 0)} | {g('x18', 0)} | {s['x18_per_mb_code']} | "
                   f"{s['x18_function_count']} / {s['symbol_regions']} | {s['x18_max_per_function']} | "
                   f"{g('x18_writes', 0)} | {g('x18_reads', 0)} | {g('x18_spill_to_stack', 0)} | {g('x18_shadow_call_stack', 0)} | "
                   f"{g('x18_rename_x9_15', 0)} | {g('x18_rename_x16_17', 0)} | {g('x18_rename_none', 0)} |")
    out += ["", "## Other instructions", "",
            "| binary | ID-reg mrs | dc zva | ic ivau | dc cvau | brk | udf | PAC | BTI | LSE | excl | SVE/SME | data B (objdump) | undecodable | $d bytes |",
            "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for s in scans:
        c, co = s["counts"], s["cache_ops"]
        md = s["elf"]["mapping_symbol_data_bytes"]
        out.append(f"| {s['label']} | {c.get('id_reg_reads', 0)} | {co.get('dc zva', 0)} | {co.get('ic ivau', 0)} | "
                   f"{co.get('dc cvau', 0)} | {c.get('brk', 0)} | {c.get('udf', 0)} | {c.get('pac', 0)} | {c.get('bti', 0)} | "
                   f"{c.get('lse_atomic', 0)} | {c.get('exclusive', 0)} | {c.get('sve_sme', 0)} | {c.get('data_bytes', 0)} | "
                   f"{c.get('undecodable', 0)} | {'-' if md is None else md} |")
    out += ["", "## TPIDR_EL0: instruction after `mrs`", ""]
    for s in scans:
        if s["tpidr_next_insn"]:
            out.append(f"- {s['label']}: " + "; ".join(f"`{k}` {v}" for k, v in s["tpidr_next_insn"][:6]))
    out += ["", "## System registers (mrs/msr)", ""]
    for s in scans:
        if s["sysregs"]:
            out.append(f"- {s['label']}: " + ", ".join(f"{k} {v}" for k, v in s["sysregs"].items()))
    if traces or mapsd:
        out += ["", "## Start-up memory (native, runner)", "",
                "| run | mmap | mmap MiB | largest MiB | lowest | highest end | MAP_FIXED | fixed <4G | hint <4G | mmap X | mprotect X | W+X | maps MiB at exit | largest map MiB | rwx maps |",
                "|---|---:|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for k in sorted(set(traces) | set(mapsd)):
            t, m = traces.get(k, {}), mapsd.get(k, {})
            tc = t.get("counts", {})
            out.append(f"| {k} | {tc.get('mmap', 0)} | {mib(tc.get('mmap_bytes', 0))} | {mib(t.get('largest_mmap', 0))} | "
                       f"{t.get('lowest', '-')} | {t.get('highest_end', '-')} | {tc.get('mmap_fixed', 0)} | "
                       f"{tc.get('mmap_fixed_below_4g', 0)} | {tc.get('mmap_hint_below_4g', 0)} | {tc.get('mmap_exec', 0)} | "
                       f"{tc.get('mprotect_exec', 0)} | {tc.get('mmap_write_exec', 0) + tc.get('mprotect_write_exec', 0)} | "
                       f"{mib(m.get('total_bytes', 0))} | {mib(m.get('largest_bytes', 0))} | {m.get('rwx_mappings', '-')} |")
    print("\n".join(out))


if __name__ == "__main__":
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "scan":
        scan(*args)
    elif cmd == "trace":
        trace(*args)
    elif cmd == "maps":
        maps_summary(*args)
    elif cmd == "summary":
        summary(*args)
    else:
        raise SystemExit(__doc__)
