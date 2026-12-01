"""Tests for lib/macho_check.py on synthetic Mach-O files.

Run with: python3 -I -m unittest discover -s tools/ios-app-build/tests
"""

import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib"))
import macho_check  # noqa: E402

BASE = 0x100000000
DYLIBS = ["/usr/lib/libSystem.B.dylib", "/usr/lib/libobjc.A.dylib",
          "/System/Library/Frameworks/Foundation.framework/Foundation",
          "/System/Library/Frameworks/UIKit.framework/UIKit"]


def segment(name, vmaddr, vmsize, fileoff, filesize, sections=()):
    body = struct.pack("<16sQQQQiiII", name.encode(), vmaddr, vmsize, fileoff, filesize, 5, 5, len(sections), 0)
    for sect_name, addr, size in sections:
        offset = addr - BASE if size else 0
        body += struct.pack("<16s16sQQIIIIIIII", sect_name.encode(), name.encode(), addr, size,
                            offset, 3, 0, 0, 0, 0, 0, 0)
    return struct.pack("<II", 0x19, 8 + len(body)) + body


def dylib(path, cmd=0xC):
    text = path.encode() + b"\0"
    text += b"\0" * (-(24 + len(text)) % 8)
    return struct.pack("<IIIIII", cmd, 24 + len(text), 24, 2, 0x10000, 0x10000) + text


def code_signature(identifier):
    ident = identifier.encode() + b"\0"
    directory = struct.pack(">IIIIIIIIIBBBBI", 0xFADE0C02, 0, 0x20400, 0x20002, 0, 44, 0, 0,
                            0xC400, 32, 2, 0, 12, 0) + ident
    directory = directory[:4] + struct.pack(">I", len(directory)) + directory[8:]
    return struct.pack(">III", 0xFADE0CC0, 20 + len(directory), 1) + struct.pack(">II", 0, 20) + directory


def build(platform=2, chained=True, pie=True, filetype=2, padding=0x1000):
    """Return a Mach-O image shaped like ld64.lld output (not runnable)."""
    data = bytearray(0xC800)
    # __TEXT: class name string. __DATA_CONST: class list. __DATA: class and class_ro.
    data[0x2000:0x200C] = b"AppDelegate\0"
    if chained:
        # Rebase in DYLD_CHAINED_PTR_64_OFFSET style with a non-zero "next" field.
        struct.pack_into("<Q", data, 0x4000, 0x8000 | (1 << 51))
        struct.pack_into("<Q", data, 0x8000, 1 << 63)  # isa: bind
        struct.pack_into("<Q", data, 0x8020, BASE + 0x8100)  # data: DYLD_CHAINED_PTR_64 style
        struct.pack_into("<Q", data, 0x8100 + 24, BASE + 0x2000)
    else:
        struct.pack_into("<Q", data, 0x4000, BASE + 0x8000)
        struct.pack_into("<Q", data, 0x8020, BASE + 0x8100)
        struct.pack_into("<Q", data, 0x8100 + 24, BASE + 0x2000)

    names = b"\0_objc_msgSend\0_OBJC_CLASS_$_UIView\0"
    fixups = struct.pack("<IIIIIII", 0, 32, 64, 80, 2, 1, 0).ljust(64, b"\0")
    fixups += struct.pack("<II", 2 | (1 << 9), 4 | (15 << 9)).ljust(16, b"\0") + names
    data[0xC000:0xC000 + len(fixups)] = fixups
    # Symbol table: one undefined symbol bound to libSystem (ordinal 1).
    strings = b"\0_malloc\0"
    data[0xC200:0xC210] = struct.pack("<IBBHQ", 1, 0x01, 0, 1 << 8, 0)
    data[0xC300:0xC300 + len(strings)] = strings
    signature = code_signature("dev.example.test")
    data[0xC400:0xC400 + len(signature)] = signature

    commands = [
        segment("__PAGEZERO", 0, BASE, 0, 0),
        segment("__TEXT", BASE, 0x4000, 0, 0x4000,
                [("__text", BASE + padding, 0x10), ("__objc_classname", BASE + 0x2000, 12)]),
        segment("__DATA_CONST", BASE + 0x4000, 0x4000, 0x4000, 0x4000, [("__objc_classlist", BASE + 0x4000, 8)]),
        segment("__DATA", BASE + 0x8000, 0x4000, 0x8000, 0x4000,
                [("__objc_data", BASE + 0x8000, 40), ("__objc_const", BASE + 0x8100, 32)]),
        segment("__LINKEDIT", BASE + 0xC000, 0x4000, 0xC000, 0x800),
        struct.pack("<III", 0xE, 32, 12) + b"/usr/lib/dyld\0".ljust(20, b"\0"),
        struct.pack("<IIIIII", 0x32, 24, platform, 0x0F0000, 0x120000, 0),
        struct.pack("<IIQQ", 0x80000028, 24, padding, 0),
        struct.pack("<IIIIII", 0x2, 24, 0xC200, 1, 0xC300, len(strings)),
    ]
    if chained:
        commands.append(struct.pack("<IIII", 0x80000034, 16, 0xC000, len(fixups)))
    else:
        commands.append(struct.pack("<II", 0x80000022, 48) + b"\0" * 40)
    commands += [dylib(path) for path in DYLIBS]
    commands.append(struct.pack("<IIII", 0x1D, 16, 0xC400, len(signature)))
    body = b"".join(commands)
    flags = 0x85 | (0x200000 if pie else 0)
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, filetype, len(commands), len(body), flags, 0)
    data[:32 + len(body)] = header + body
    return bytes(data)


class ParseTests(unittest.TestCase):
    def test_reads_header_and_load_commands(self):
        info = macho_check.parse(build())
        self.assertEqual(info["filetype"], "MH_EXECUTE")
        self.assertTrue(info["pie"])
        self.assertEqual(info["build_version"], {"platform": "ios", "minos": "15.0.0", "sdk": "18.0.0"})
        self.assertEqual([d["path"] for d in info["dylibs"]], DYLIBS)
        self.assertIn("LC_DYLD_CHAINED_FIXUPS", info["load_commands"])
        self.assertEqual(info["entry_offset"], "0x1000")

    def test_reads_chained_imports_with_their_libraries(self):
        info = macho_check.parse(build())
        self.assertEqual(info["imports"], [("_OBJC_CLASS_$_UIView", DYLIBS[3]), ("_objc_msgSend", DYLIBS[1])])

    def test_falls_back_to_symbol_table_imports(self):
        info = macho_check.parse(build(chained=False))
        self.assertEqual(info["imports"], [("_malloc", DYLIBS[0])])

    def test_reads_objc_class_names(self):
        self.assertEqual(macho_check.parse(build())["objc_classes"], ["AppDelegate"])
        self.assertEqual(macho_check.parse(build(chained=False))["objc_classes"], ["AppDelegate"])

    def test_reads_adhoc_signature(self):
        blob = macho_check.parse(build())["code_signature"]["blobs"][0]
        self.assertEqual(blob["identifier"], "dev.example.test")
        self.assertTrue(blob["adhoc"])
        self.assertTrue(blob["linker_signed"])

    def test_header_padding(self):
        self.assertGreaterEqual(macho_check.parse(build(padding=0x1000))["header_free_bytes"], 1024)
        self.assertLess(macho_check.parse(build(padding=0x500))["header_free_bytes"], 1024)

    def test_rejects_other_files(self):
        with self.assertRaises(macho_check.MachOError):
            macho_check.parse(b"\x7fELF" + b"\0" * 60)

    def test_picks_arm64_slice_of_universal_file(self):
        thin = build()
        fat = struct.pack(">II", 0xCAFEBABE, 1) + struct.pack(">iiIII", 0x0100000C, 0, 0x1000, len(thin), 12)
        fat = fat.ljust(0x1000, b"\0") + thin
        self.assertEqual(macho_check.parse(fat)["filetype"], "MH_EXECUTE")


class CheckTests(unittest.TestCase):
    def run_main(self, data, *args):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "App")
            with open(path, "wb") as handle:
                handle.write(data)
            with open(os.devnull, "w") as null:
                saved, sys.stdout = sys.stdout, null
                try:
                    return macho_check.main([*args, path])
                finally:
                    sys.stdout = saved

    def test_valid_device_executable_passes(self):
        self.assertEqual(self.run_main(build(), "--expect-platform", "ios"), 0)

    def test_wrong_platform_fails(self):
        self.assertEqual(self.run_main(build(platform=7), "--expect-platform", "ios"), 1)
        self.assertEqual(self.run_main(build(platform=7), "--expect-platform", "ios-simulator"), 0)

    def test_non_pie_and_dylib_fail(self):
        self.assertEqual(self.run_main(build(pie=False)), 1)
        self.assertEqual(self.run_main(build(filetype=6)), 1)

    def test_weak_lookup_import_passes_and_flat_lookup_fails(self):
        info = macho_check.parse(build())
        info["imports"].append(("__Znwm", "weak-lookup"))
        self.assertTrue(macho_check.checks(info, "ios")["every import bound to a linked library or weak lookup"])
        info["imports"].append(("_missing", "flat-lookup"))
        self.assertFalse(macho_check.checks(info, "ios")["every import bound to a linked library or weak lookup"])

    def test_in_process_loader_checks(self):
        self.assertEqual(self.run_main(build(padding=0x500)), 1)
        info = macho_check.parse(build())
        info["segments"]["__TEXT"]["vmaddr"] = hex(0x200000000)
        self.assertFalse(macho_check.checks(info, "ios")["in-process loaders: standard __PAGEZERO and __TEXT layout"])

    def test_json_output(self):
        self.assertEqual(self.run_main(build(), "--json"), 0)

    def test_compare_lists_differences(self):
        a = macho_check.parse(build())
        b = macho_check.parse(build(chained=False))
        lines = macho_check.compare(a, b)
        self.assertTrue(any(line.startswith("load commands differ") for line in lines))
        self.assertIn(f"import _malloc: A - B {DYLIBS[0]}", lines)
        self.assertEqual(macho_check.compare(a, a), [])


if __name__ == "__main__":
    unittest.main()
