"""Read and check the structure of an arm64 iOS Mach-O executable.

Python standard library only. Reports the file type, flags, load commands,
linked libraries, LC_BUILD_VERSION, entry point, code signature, imported
symbols with the library each one binds to, and the Objective-C classes
defined in the file.

Usage:
  macho_check.py [--expect-platform ios|ios-simulator] [--json] FILE
  macho_check.py --compare FILE_A FILE_B

The first form exits with status 1 when a structural check fails. The second
prints the differences between two executables (load commands, libraries,
build version and imported symbols) and always exits with status 0.
"""

import argparse
import json
import struct
import sys

LOAD_COMMANDS = {
    0x2: "LC_SYMTAB", 0xB: "LC_DYSYMTAB", 0xC: "LC_LOAD_DYLIB", 0xE: "LC_LOAD_DYLINKER",
    0x19: "LC_SEGMENT_64", 0x1B: "LC_UUID", 0x1D: "LC_CODE_SIGNATURE",
    0x1E: "LC_SEGMENT_SPLIT_INFO", 0x26: "LC_FUNCTION_STARTS", 0x29: "LC_DATA_IN_CODE",
    0x2A: "LC_SOURCE_VERSION", 0x2C: "LC_ENCRYPTION_INFO_64", 0x32: "LC_BUILD_VERSION",
    0x80000018: "LC_LOAD_WEAK_DYLIB", 0x8000001C: "LC_RPATH", 0x8000001F: "LC_REEXPORT_DYLIB",
    0x80000022: "LC_DYLD_INFO_ONLY", 0x80000028: "LC_MAIN", 0x80000033: "LC_DYLD_EXPORTS_TRIE",
    0x80000034: "LC_DYLD_CHAINED_FIXUPS", 0x24: "LC_VERSION_MIN_MACOSX",
    0x25: "LC_VERSION_MIN_IPHONEOS",
}
DYLIB_COMMANDS = (0xC, 0x80000018, 0x8000001F)
PLATFORMS = {1: "macos", 2: "ios", 3: "tvos", 4: "watchos", 6: "maccatalyst", 7: "ios-simulator"}
FILE_TYPES = {1: "MH_OBJECT", 2: "MH_EXECUTE", 6: "MH_DYLIB", 8: "MH_BUNDLE"}
CPU_TYPE_ARM64 = 0x0100000C
MH_MAGIC_64 = 0xFEEDFACF
MH_PIE = 0x200000
CHAINED_TARGET_MASK = (1 << 36) - 1


class MachOError(ValueError):
    pass


def version_string(value):
    return f"{value >> 16}.{(value >> 8) & 0xFF}.{value & 0xFF}"


def c_string(data, offset):
    end = data.find(b"\0", offset)
    if end < 0:
        raise MachOError(f"unterminated string at {offset:#x}")
    return data[offset:end].decode("utf-8", errors="replace")


def parse_code_signature(blob):
    """Summarise an embedded signature SuperBlob (big-endian)."""
    magic, _length, count = struct.unpack_from(">III", blob, 0)
    slots = {0: "CodeDirectory", 2: "Requirements", 5: "Entitlements", 7: "DER-Entitlements",
             0x1000: "AlternateCodeDirectory", 0x10000: "CMS-Signature"}
    info = {"magic": hex(magic), "blobs": []}
    for index in range(count):
        slot, offset = struct.unpack_from(">II", blob, 12 + 8 * index)
        blob_magic, blob_length = struct.unpack_from(">II", blob, offset)
        entry = {"slot": slots.get(slot, hex(slot)), "magic": hex(blob_magic), "length": blob_length}
        if blob_magic == 0xFADE0C02:
            (_m, _l, version, flags, _hash_offset, ident_offset, _special, _code, _limit,
             _hash_size, hash_type) = struct.unpack_from(">IIIIIIIIIBB", blob, offset)
            entry.update(
                version=hex(version), flags=hex(flags), adhoc=bool(flags & 0x2),
                linker_signed=bool(flags & 0x20000),
                identifier=c_string(blob, offset + ident_offset),
                hash_type={1: "sha1", 2: "sha256"}.get(hash_type, hash_type))
        info["blobs"].append(entry)
    return info


def parse_chained_imports(data, offset, size, dylibs):
    """Return [(name, library)] from an LC_DYLD_CHAINED_FIXUPS payload."""
    blob = data[offset:offset + size]
    (_version, _starts, imports_offset, symbols_offset, count, imports_format,
     _symbols_format) = struct.unpack_from("<IIIIIII", blob, 0)
    result = []
    for index in range(count):
        if imports_format in (1, 2):
            stride = 4 if imports_format == 1 else 8
            raw = struct.unpack_from("<I", blob, imports_offset + stride * index)[0]
            ordinal, name_offset = raw & 0xFF, raw >> 9
            special = {0: "self", 0xFF: "main-executable", 0xFE: "flat-lookup", 0xFD: "weak-lookup"}
        elif imports_format == 3:
            raw = struct.unpack_from("<Q", blob, imports_offset + 16 * index)[0]
            ordinal, name_offset = raw & 0xFFFF, raw >> 32
            special = {0: "self", 0xFFFF: "main-executable", 0xFFFE: "flat-lookup", 0xFFFD: "weak-lookup"}
        else:
            raise MachOError(f"unknown chained import format {imports_format}")
        name = c_string(blob, symbols_offset + name_offset)
        result.append((name, library_for_ordinal(ordinal, dylibs, special)))
    return result


def library_for_ordinal(ordinal, dylibs, special):
    if ordinal in special:
        return special[ordinal]
    if 1 <= ordinal <= len(dylibs):
        return dylibs[ordinal - 1]["path"]
    return f"ordinal-{ordinal}"


def symtab_imports(data, symoff, nsyms, stroff, dylibs):
    """Return [(name, library)] for undefined external symbols in LC_SYMTAB."""
    special = {0: "self", 0xFE: "main-executable", 0xFF: "flat-lookup"}
    result = []
    for index in range(nsyms):
        strx, ntype, _sect, desc, _value = struct.unpack_from("<IBBHQ", data, symoff + 16 * index)
        if ntype & 0xE0:  # debugging entry
            continue
        if (ntype & 0x0E) == 0 and (ntype & 0x01):
            name = c_string(data, stroff + strx)
            result.append((name, library_for_ordinal((desc >> 8) & 0xFF, dylibs, special)))
    return result


class Image:
    def __init__(self, data, segments):
        self.data = data
        self.segments = segments
        text = segments.get("__TEXT")
        self.base = int(text["vmaddr"], 16) if text else 0

    def offset_of(self, address):
        for seg in self.segments.values():
            start, size, fileoff = int(seg["vmaddr"], 16), int(seg["filesize"], 16), int(seg["fileoff"], 16)
            if start <= address < start + size:
                return fileoff + address - start
        raise MachOError(f"address {address:#x} is not backed by file data")

    def pointer(self, address):
        """Read a pointer that is either plain or a chained-fixup rebase."""
        raw = struct.unpack_from("<Q", self.data, self.offset_of(address))[0]
        if raw >> 63:
            return None  # a bind to an imported symbol
        target = raw & CHAINED_TARGET_MASK
        if target < self.base:
            target += self.base  # DYLD_CHAINED_PTR_64_OFFSET stores image offsets
        return target


def objc_class_names(image, sections):
    section = sections.get("__objc_classlist")
    if not section:
        return []
    names = []
    for slot in range(int(section["size"], 16) // 8):
        cls = image.pointer(int(section["addr"], 16) + 8 * slot)
        if cls is None:
            continue
        ro = image.pointer(cls + 32)
        if ro is None:
            continue
        name = image.pointer((ro & ~0x7) + 24)
        if name is not None:
            names.append(c_string(image.data, image.offset_of(name)))
    return names


def parse(data):
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic in (0xBEBAFECA, 0xBFBAFECA):  # universal file, header is big-endian
        count = struct.unpack_from(">I", data, 4)[0]
        for index in range(count):
            cpu, _sub, offset, size, _align = struct.unpack_from(">iiIII", data, 8 + 20 * index)
            if cpu & 0xFFFFFFFF == CPU_TYPE_ARM64:
                return parse(data[offset:offset + size])
        raise MachOError("universal file without an arm64 slice")
    if magic != MH_MAGIC_64:
        raise MachOError(f"not a 64-bit little-endian Mach-O file (magic {magic:#x})")
    cpu, _sub, file_type, ncmds, sizeofcmds, flags, _reserved = struct.unpack_from("<iiIIIII", data, 4)
    result = {
        "cputype": hex(cpu & 0xFFFFFFFF), "filetype": FILE_TYPES.get(file_type, file_type),
        "flags": hex(flags), "pie": bool(flags & MH_PIE), "load_commands": [], "dylibs": [],
        "segments": {}, "imports": [], "objc_classes": [],
    }
    sections = {}
    first_section_offset = None
    symtab = chained = None
    offset = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        result["load_commands"].append(LOAD_COMMANDS.get(cmd, hex(cmd)))
        if cmd == 0x19:
            name = data[offset + 8:offset + 24].rstrip(b"\0").decode()
            vmaddr, vmsize, fileoff, filesize, _maxprot, _initprot, nsects, _flags = \
                struct.unpack_from("<QQQQiiII", data, offset + 24)
            names = []
            for index in range(nsects):
                base = offset + 72 + 80 * index
                sect_name = data[base:base + 16].rstrip(b"\0").decode()
                addr, sect_size, sect_offset = struct.unpack_from("<QQI", data, base + 32)
                if sect_offset and (first_section_offset is None or sect_offset < first_section_offset):
                    first_section_offset = sect_offset
                sections.setdefault(sect_name, {"segment": name, "addr": hex(addr), "size": hex(sect_size)})
                names.append(sect_name)
            result["segments"][name] = {"vmaddr": hex(vmaddr), "vmsize": hex(vmsize),
                                        "fileoff": hex(fileoff), "filesize": hex(filesize),
                                        "sections": names}
        elif cmd in DYLIB_COMMANDS:
            name_offset, _timestamp, current, compat = struct.unpack_from("<IIII", data, offset + 8)
            result["dylibs"].append({
                "path": c_string(data, offset + name_offset), "current": version_string(current),
                "compatibility": version_string(compat),
                "kind": LOAD_COMMANDS[cmd].replace("LC_", "").lower()})
        elif cmd == 0x32:
            platform, minos, sdk, _ntools = struct.unpack_from("<IIII", data, offset + 8)
            result["build_version"] = {"platform": PLATFORMS.get(platform, platform),
                                       "minos": version_string(minos), "sdk": version_string(sdk)}
        elif cmd == 0x80000028:
            entry, _stack = struct.unpack_from("<QQ", data, offset + 8)
            result["entry_offset"] = hex(entry)
        elif cmd == 0x2C:
            _cryptoff, _cryptsize, cryptid = struct.unpack_from("<III", data, offset + 8)
            result["encrypted"] = cryptid != 0
        elif cmd == 0x1D:
            dataoff, datasize = struct.unpack_from("<II", data, offset + 8)
            result["code_signature"] = parse_code_signature(data[dataoff:dataoff + datasize])
        elif cmd == 0x2:
            symtab = struct.unpack_from("<IIII", data, offset + 8)
        elif cmd == 0x80000034:
            chained = struct.unpack_from("<II", data, offset + 8)
        offset += size
    if first_section_offset is not None:
        result["header_free_bytes"] = first_section_offset - (32 + sizeofcmds)
    if chained:
        imports = parse_chained_imports(data, chained[0], chained[1], result["dylibs"])
    elif symtab:
        imports = symtab_imports(data, symtab[0], symtab[1], symtab[2], result["dylibs"])
    else:
        imports = []
    result["imports"] = sorted({name: lib for name, lib in imports}.items())
    result["objc_classes"] = objc_class_names(Image(data, result["segments"]), sections)
    return result


def checks(info, platform):
    paths = {d["path"] for d in info["dylibs"]}
    # Weak lookup is how weak definitions such as C++ operator new are bound.
    unbound = [name for name, lib in info["imports"] if lib not in paths and lib != "weak-lookup"]
    pagezero = info["segments"].get("__PAGEZERO", {})
    text = info["segments"].get("__TEXT", {})
    return {
        "arm64": info["cputype"] == hex(CPU_TYPE_ARM64),
        "MH_EXECUTE": info["filetype"] == "MH_EXECUTE",
        "MH_PIE": info["pie"],
        f"LC_BUILD_VERSION platform {platform}": info.get("build_version", {}).get("platform") == platform,
        "LC_MAIN": "entry_offset" in info,
        "LC_LOAD_DYLINKER": "LC_LOAD_DYLINKER" in info["load_commands"],
        "chained fixups or dyld info": ("LC_DYLD_CHAINED_FIXUPS" in info["load_commands"]
                                        or "LC_DYLD_INFO_ONLY" in info["load_commands"]),
        "links libSystem": "/usr/lib/libSystem.B.dylib" in paths,
        "links libobjc": "/usr/lib/libobjc.A.dylib" in paths,
        "links UIKit": "/System/Library/Frameworks/UIKit.framework/UIKit" in paths,
        "__PAGEZERO segment": "__PAGEZERO" in info["segments"],
        "Objective-C class list": bool(info["objc_classes"]),
        "every import bound to a linked library or weak lookup": not unbound,
        "not encrypted": not info.get("encrypted", False),
        # Installers that run apps inside their own process (LiveContainer's
        # README, "How does it work?") rewrite __PAGEZERO to 0x4000 bytes at
        # 0xFFFFC000, change MH_EXECUTE to MH_DYLIB, inject a load command for
        # their TweakLoader, dlopen the executable and jump to its entry point.
        # That needs the standard layout, PIE, LC_MAIN and free header space.
        "in-process loaders: standard __PAGEZERO and __TEXT layout": (
            pagezero.get("vmaddr") == "0x0" and pagezero.get("vmsize") == hex(1 << 32)
            and text.get("vmaddr") == hex(1 << 32)),
        "in-process loaders: at least 1024 bytes free after load commands": info.get("header_free_bytes", 0) >= 1024,
    }


def compare(a, b):
    """Return lines describing how executable b differs from executable a."""
    lines = []
    if a["load_commands"] != b["load_commands"]:
        lines.append("load commands differ:")
        lines.append("  A: " + " ".join(a["load_commands"]))
        lines.append("  B: " + " ".join(b["load_commands"]))
    dylibs_a = [(d["path"], d["kind"]) for d in a["dylibs"]]
    dylibs_b = [(d["path"], d["kind"]) for d in b["dylibs"]]
    for path, kind in dylibs_a:
        if (path, kind) not in dylibs_b:
            lines.append(f"library only in A: {path} ({kind})")
    for path, kind in dylibs_b:
        if (path, kind) not in dylibs_a:
            lines.append(f"library only in B: {path} ({kind})")
    if a.get("build_version") != b.get("build_version"):
        lines.append(f"build version: A {a.get('build_version')} B {b.get('build_version')}")
    imports_a, imports_b = dict(a["imports"]), dict(b["imports"])
    for name in sorted(set(imports_a) | set(imports_b)):
        lib_a, lib_b = imports_a.get(name), imports_b.get(name)
        if lib_a != lib_b:
            lines.append(f"import {name}: A {lib_a or '-'} B {lib_b or '-'}")
    if sorted(a["objc_classes"]) != sorted(b["objc_classes"]):
        lines.append(f"classes: A {sorted(a['objc_classes'])} B {sorted(b['objc_classes'])}")
    return lines


def load(path):
    with open(path, "rb") as handle:
        return parse(handle.read())


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--expect-platform", default="ios", choices=["ios", "ios-simulator"])
    parser.add_argument("--json", action="store_true", help="print the parsed data and checks as JSON")
    parser.add_argument("--compare", action="store_true", help="compare two executables")
    parser.add_argument("files", nargs="+")
    args = parser.parse_args(argv)
    if args.compare:
        if len(args.files) != 2:
            parser.error("--compare takes two files")
        a, b = load(args.files[0]), load(args.files[1])
        lines = compare(a, b)
        print(f"A: {args.files[0]}\nB: {args.files[1]}")
        print("\n".join(lines) if lines else "no differences in load commands, libraries or imports")
        return 0
    status = 0
    for path in args.files:
        info = load(path)
        results = checks(info, args.expect_platform)
        if args.json:
            print(json.dumps({"file": path, "parsed": info, "checks": results}, indent=2))
        else:
            print(path)
            build = info.get("build_version", {})
            print(f"  platform {build.get('platform')} minos {build.get('minos')} sdk {build.get('sdk')}")
            print("  libraries: " + ", ".join(d["path"] for d in info["dylibs"]))
            print("  classes: " + ", ".join(info["objc_classes"]))
            print(f"  imports: {len(info['imports'])}, header padding: {info.get('header_free_bytes')} bytes")
            signature = info.get("code_signature")
            if signature:
                cd = next((b for b in signature["blobs"] if "identifier" in b), {})
                print(f"  signature: adhoc={cd.get('adhoc')} linker_signed={cd.get('linker_signed')}")
            else:
                print("  signature: none")
            for name, ok in results.items():
                print(("  PASS " if ok else "  FAIL ") + name)
            paths = {d["path"] for d in info["dylibs"]} | {"weak-lookup"}
            for name, lib in info["imports"]:
                if lib not in paths:
                    print(f"  unbound import {name}: {lib}")
        if not all(results.values()):
            status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())
