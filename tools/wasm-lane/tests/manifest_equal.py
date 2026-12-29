#!/usr/bin/env python3
"""The manifest termios jit-exec builds natively (app/GuestJitCore.c, run
here through tests/native/core_test with POSIX file access) must equal the
one the Python front end builds, for every fixture and both tools.

  manifest_equal.py CORE_TEST_BINARY
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "host"))
from paths import LANE  # noqa: E402,F401
import termios_jit  # noqa: E402
from run_tests import prepare  # noqa: E402


def main():
    binary = sys.argv[1]
    work = os.path.realpath(tempfile.mkdtemp(prefix="lane-manifest-"))
    prepare(work)
    # Cases the fixtures lack: a symbolic link to a directory, a broken link,
    # skipped version-control directories, a file that cannot be read.
    extra = os.path.join(work, "edge")
    os.makedirs(os.path.join(extra, "src", "deep", "er"))
    os.makedirs(os.path.join(extra, ".git", "objects"))
    os.makedirs(os.path.join(extra, "node_modules", "@scope", "pkg"))
    for path, text in (("src/a.ts", "export {};\n"), ("src/deep/er/b.d.ts", "declare const b: 1;\n"),
                       ("src/c.json", "{}\n"), ("src/d.js", "x\n"), (".git/HEAD", "ref\n"),
                       ("node_modules/@scope/pkg/package.json", "{}\n"),
                       ("node_modules/@scope/pkg/index.d.ts", "export {};\n"),
                       ("node_modules/@scope/pkg/index.js", "x\n"), ("src/unreadable.ts", "x\n")):
        with open(os.path.join(extra, path), "w") as f:
            f.write(text)
    os.symlink("deep", os.path.join(extra, "src", "linked-dir"))
    os.symlink("missing.ts", os.path.join(extra, "src", "broken.ts"))
    os.chmod(os.path.join(extra, "src", "unreadable.ts"), 0)
    cases = []
    for name in sorted(os.listdir(work)):
        directory = os.path.join(work, name)
        if os.path.isdir(directory):
            cases += [(name, "tsc"), (name, "esbuild")]
    failed = 0
    for name, tool in cases:
        cwd = os.path.join(work, name)
        fileset, root, options = termios_jit.build_job(tool, [], cwd)
        expected = {"files": fileset.files(), "roots": fileset.roots}
        spec = termios_jit.TOOLS[tool]
        out = subprocess.run([binary, "manifest", tool, root, options["tool_dir"]] + spec["files"],
                             capture_output=True, text=True)
        if out.returncode != 0:
            print("FAIL %s/%s: %s" % (name, tool, out.stderr.strip()))
            failed += 1
            continue
        actual = json.loads(out.stdout)
        if actual == expected:
            print("PASS %s/%s: %d entries, %d hashed" % (
                name, tool, len(expected["files"]), sum(1 for f in expected["files"] if "h" in f)))
            continue
        failed += 1
        a = {f["p"]: f for f in actual["files"]}
        e = {f["p"]: f for f in expected["files"]}
        print("FAIL %s/%s: roots %s vs %s" % (name, tool, actual["roots"], expected["roots"]))
        for p in sorted(set(a) | set(e)):
            if a.get(p) != e.get(p):
                print("   native %s\n   python %s" % (a.get(p), e.get(p)))
    print("%d of %d manifests equal" % (len(cases) - failed, len(cases)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
