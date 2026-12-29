"""Read the mini-SDK annotations, write and check its .tbd stubs, and explain
build errors. Python standard library only.

Usage:
  minisdk.py check [SDK_DIR]          verify that every stub matches the headers
  minisdk.py write [SDK_DIR]          regenerate the stubs from the headers
  minisdk.py hints LOG [SDK_DIR]      print hints for compiler and linker errors in LOG

The headers in SDK_DIR/include are the source of truth. Each class, function
and variable carries MINISDK_CLASS, MINISDK_FUNC or MINISDK_DATA with the
library that exports it on iOS; SDK_DIR/compiler-runtime.txt lists symbols
the compiler and linker reference without a declaration. The stub of each
library lists exactly those names, so every stub entry is declared or
explained, and every declared class, function and variable has a stub entry.
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_SDK = os.path.join(os.path.dirname(HERE), "sdk")
TARGETS = "[ arm64-ios, arm64-ios-simulator ]"

ANNOTATION = re.compile(r"\bMINISDK_(CLASS|FUNC|DATA)\(\s*([A-Za-z][\w+]*)\s*,\s*([0-9.]+)\s*\)")
INTERFACE = re.compile(r"^\s*@interface\s+(\w+)\s*(\(|:|$|\{|<)")
FUNC_NAME = re.compile(r"(\w+)\s*\(")
DATA_NAME = re.compile(r"(\w+)\s*(?:\[[^\]]*\])?\s*;")


class SdkError(Exception):
    pass


def stub_path(sdk, library):
    if library.startswith("lib"):
        return os.path.join(sdk, "usr", "lib", library + ".tbd")
    return os.path.join(sdk, "System", "Library", "Frameworks", f"{library}.framework", f"{library}.tbd")


def install_name(library):
    if library == "libSystem":
        return "/usr/lib/libSystem.B.dylib"
    if library == "libobjc":
        return "/usr/lib/libobjc.A.dylib"
    if library == "libc++":
        return "/usr/lib/libc++.1.dylib"
    return f"/System/Library/Frameworks/{library}.framework/{library}"


def headers(sdk):
    root = os.path.join(sdk, "include")
    for base, dirs, files in os.walk(root):
        dirs.sort()
        for name in sorted(files):
            if name.endswith(".h"):
                yield os.path.join(base, name)


def declarations(sdk):
    """Return a list of dicts: kind, name, symbol, library, version, file, line."""
    found = []
    errors = []
    for path in headers(sdk):
        rel = os.path.relpath(path, sdk)
        with open(path) as handle:
            lines = handle.read().split("\n")
        pending = None
        for number, line in enumerate(lines, 1):
            if line.lstrip().startswith("#define"):
                continue
            match = ANNOTATION.search(line)
            if match:
                kind, library, version = match.groups()
                rest = line[match.end():]
                if kind == "CLASS":
                    pending = (library, version, number)
                    continue
                pattern = FUNC_NAME if kind == "FUNC" else DATA_NAME
                name_match = pattern.search(rest)
                if not name_match:
                    errors.append(f"{rel}:{number}: cannot find the name after MINISDK_{kind}")
                    continue
                name = name_match.group(1)
                found.append({"kind": kind.lower(), "name": name, "symbol": "_" + name, "library": library,
                              "version": version, "file": rel, "line": number})
                continue
            interface = INTERFACE.match(line)
            if interface:
                name, after = interface.groups()
                if after == "(":
                    continue  # category
                if pending is None:
                    errors.append(f"{rel}:{number}: @interface {name} has no MINISDK_CLASS annotation")
                    continue
                library, version, _ = pending
                found.append({"kind": "class", "name": name, "symbol": name, "library": library,
                              "version": version, "file": rel, "line": number})
                pending = None
            elif pending and line.strip() and not line.strip().startswith(("__attribute__", "//", "/*", "*")):
                errors.append(f"{rel}:{pending[2]}: MINISDK_CLASS is not followed by an @interface")
                pending = None
    if errors:
        raise SdkError("\n".join(errors))
    return found


def runtime_symbols(sdk):
    result = []
    with open(os.path.join(sdk, "compiler-runtime.txt")) as handle:
        for number, raw in enumerate(handle, 1):
            line = raw.split("#", 1)[0].split()
            if not line:
                continue
            if len(line) not in (2, 3) or (len(line) == 3 and line[2] != "weak"):
                raise SdkError(f"compiler-runtime.txt:{number}: expected LIBRARY SYMBOL [weak]")
            result.append({"library": line[0], "symbol": line[1], "weak": len(line) == 3})
    return result


def wrap(key, items):
    lines, current = [], f"    {key + ':':<17}[ "
    for index, item in enumerate(items):
        piece = item + (", " if index < len(items) - 1 else " ]")
        if len(current) + len(piece) > 84 and current.strip() not in ("[", f"{key}: ["):
            lines.append(current.rstrip())
            current = " " * 23
        current += piece
    lines.append(current)
    return "\n".join(lines)


def render_stubs(sdk):
    """Return {path: text} for every library named by a declaration or the runtime list."""
    entries = {}
    for item in declarations(sdk):
        bucket = entries.setdefault(item["library"], {"symbols": set(), "weak": set(), "classes": set()})
        bucket["classes" if item["kind"] == "class" else "symbols"].add(item["symbol"])
    for item in runtime_symbols(sdk):
        bucket = entries.setdefault(item["library"], {"symbols": set(), "weak": set(), "classes": set()})
        bucket["weak" if item["weak"] else "symbols"].add(item["symbol"])
    order = lambda name: (name.lstrip("_").lower(), name)  # noqa: E731
    stubs = {}
    for library, bucket in sorted(entries.items()):
        text = [
            "--- !tapi-tbd",
            "# ios-app-build mini-SDK: hand-written linker stub (text-based dylib, TAPI v4).",
            "# Generated by lib/minisdk.py from the annotations in sdk/include and from",
            "# sdk/compiler-runtime.txt; edit those and run `minisdk.py write`.",
            "# No content from Apple's SDK.",
            "tbd-version:     4",
            f"targets:         {TARGETS}",
            f"install-name:    '{install_name(library)}'",
            "exports:",
            f"  - targets:         {TARGETS}",
        ]
        if bucket["symbols"]:
            text.append(wrap("symbols", sorted(bucket["symbols"], key=order)))
        if bucket["weak"]:
            text.append(wrap("weak-symbols", sorted(bucket["weak"], key=order)))
        if bucket["classes"]:
            text.append(wrap("objc-classes", sorted(bucket["classes"], key=order)))
        text.append("...")
        stubs[stub_path(sdk, library)] = "\n".join(text) + "\n"
    return stubs


def existing_stubs(sdk):
    found = []
    for base, dirs, files in os.walk(sdk):
        dirs.sort()
        found += [os.path.join(base, f) for f in sorted(files) if f.endswith(".tbd")]
    return found


def check(sdk):
    problems = []
    stubs = render_stubs(sdk)
    for path, text in stubs.items():
        rel = os.path.relpath(path, sdk)
        if not os.path.exists(path):
            problems.append(f"{rel}: missing; run minisdk.py write")
            continue
        with open(path) as handle:
            if handle.read() != text:
                problems.append(f"{rel}: does not match the header annotations; run minisdk.py write")
    for path in existing_stubs(sdk):
        if path not in stubs:
            problems.append(f"{os.path.relpath(path, sdk)}: no declaration names this library")
    names = {}
    for item in declarations(sdk):
        key = (item["kind"] == "class", item["name"])
        if key in names:
            problems.append(f"{item['file']}:{item['line']}: {item['name']} is also declared at {names[key]}")
        names[key] = f"{item['file']}:{item['line']}"
    return problems


def write(sdk):
    for path, text in render_stubs(sdk).items():
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as handle:
            handle.write(text)


UNDEFINED = re.compile(r"undefined symbol: (\S+)")
NO_SELECTOR = re.compile(r"no visible @interface for '(\w+)' declares the selector '([^']+)'")
NO_CLASS_METHOD = re.compile(r"no known class method for selector '([^']+)'")
NO_INSTANCE_METHOD = re.compile(r"(?:instance method|no known instance method for selector) '-?([^']+)'")
UNKNOWN_TYPE = re.compile(r"unknown type name '(\w+)'|receiver '(\w+)' for class message is not declared|"
                          r"use of undeclared identifier '(\w+)'|call to undeclared function '(\w+)'")
UNAVAILABLE = re.compile(r"'([^']+)' is only available on iOS ([0-9.]+) or newer")


def hints(log_text, sdk):
    try:
        known = declarations(sdk)
    except SdkError:
        known = []
    classes = {d["name"]: d for d in known if d["kind"] == "class"}
    symbols = {d["symbol"]: d for d in known if d["kind"] != "class"}
    out = []

    def add(line):
        if line not in out:
            out.append(line)

    for match in NO_SELECTOR.finditer(log_text):
        cls, selector = match.groups()
        where = classes.get(cls)
        place = f"sdk/{where['file']} (@interface {cls})" if where else f"the @interface of {cls}"
        add(f"hint: declare the method '{selector}' of {cls} in {place}, with the signature from Apple's "
            f"documentation and MINISDK_IOS(version) if it is newer than the class.")
    for match in NO_CLASS_METHOD.finditer(log_text):
        add(f"hint: declare the class method '+{match.group(1)}' in the @interface of its class under sdk/include.")
    for match in UNKNOWN_TYPE.finditer(log_text):
        name = next(g for g in match.groups() if g)
        if name in classes:
            add(f"hint: {name} is declared in sdk/{classes[name]['file']}; import that header.")
        else:
            add(f"hint: {name} is not in the mini-SDK. Declare it in the header of its framework under "
                f"sdk/include with MINISDK_CLASS, MINISDK_FUNC or MINISDK_DATA (library, iOS version), "
                f"then run lib/minisdk.py write.")
    for match in UNAVAILABLE.finditer(log_text):
        add(f"hint: '{match.group(1)}' needs iOS {match.group(2)}; raise MIN_IOS in app.conf or wrap the "
            f"call in `if (@available(iOS {match.group(2)}, *)) {{ ... }}`.")
    for match in UNDEFINED.finditer(log_text):
        symbol = match.group(1)
        if symbol.startswith(("_OBJC_CLASS_$_", "_OBJC_METACLASS_$_")):
            name = symbol.split("$_", 1)[1]
            where = classes.get(name)
            if where:
                add(f"hint: {name} is declared for {where['library']} in sdk/{where['file']}; run "
                    f"lib/minisdk.py write so {os.path.relpath(stub_path(sdk, where['library']), sdk)} lists it.")
            else:
                add(f"hint: class {name} is used but not declared: add an @interface with "
                    f"MINISDK_CLASS(LIBRARY, VERSION) to the header of the framework that exports it, "
                    f"then run lib/minisdk.py write.")
        elif symbol in symbols:
            where = symbols[symbol]
            add(f"hint: {symbol[1:]} is declared for {where['library']} in sdk/{where['file']}; run "
                f"lib/minisdk.py write to update its stub.")
        else:
            add(f"hint: {symbol} is not declared: if the code calls it, declare it with MINISDK_FUNC or "
                f"MINISDK_DATA in the header of its library; if the compiler emits it, add a line to "
                f"sdk/compiler-runtime.txt. Then run lib/minisdk.py write.")
    return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv or argv[0] not in ("check", "write", "hints"):
        print(__doc__.strip().split("\n\n")[1], file=sys.stderr)
        return 2
    command = argv[0]
    if command == "hints":
        if len(argv) < 2:
            return 2
        sdk = argv[2] if len(argv) > 2 else DEFAULT_SDK
        with open(argv[1], errors="replace") as handle:
            for line in hints(handle.read(), sdk):
                print(line)
        return 0
    sdk = argv[1] if len(argv) > 1 else DEFAULT_SDK
    try:
        if command == "write":
            write(sdk)
            return 0
        problems = check(sdk)
    except SdkError as error:
        print(error, file=sys.stderr)
        return 1
    for problem in problems:
        print(problem, file=sys.stderr)
    if not problems:
        count = len(declarations(sdk))
        print(f"mini-SDK consistent: {count} declarations, {len(runtime_symbols(sdk))} runtime symbols, "
              f"{len(render_stubs(sdk))} stubs")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
