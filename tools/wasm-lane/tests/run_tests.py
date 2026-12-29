#!/usr/bin/env python3
"""JIT lane tests in one browser engine.

  run_tests.py [--browser chromium|chrome-webdriver|safari] [--report FILE] [--only NAME,...]

Needs vendor/ (fetch_vendor.py --group lane,fixtures) and Node for the
reference runs. For every fixture the lane's output must equal the real tool
run under Node with the same pinned package: tsc diagnostics text, exit status,
and for esbuild stdout, stderr and the bytes of every output file. The other
tests cover the protocol (content cache, pack transfer, cancellation, time
limit), the no-network policy and the front end's output path checks.
"""
import argparse
import base64
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import traceback
import urllib.request
import http.server
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "host"))
from paths import LANE, BUNDLE, FRONT_END, VENDOR  # noqa: E402

import termios_jit  # noqa: E402
import lane_host  # noqa: E402
from browsers import open_browser  # noqa: E402
import gen_midsize  # noqa: E402

TSC = os.path.join(VENDOR, "typescript", "lib", "tsc.js")
ESBUILD = os.path.join(VENDOR, "esbuild-wasm", "bin", "esbuild")
NODE = os.environ.get("NODE", shutil.which("node") or "node")


def prepare(work):
    """Copy the fixtures into WORK and complete them (types, generated code)."""
    src = os.path.join(HERE, "fixtures")
    for name in os.listdir(src):
        if os.path.isdir(os.path.join(src, name)):
            shutil.copytree(os.path.join(src, name), os.path.join(work, name), symlinks=True)
    gen_midsize.generate(os.path.join(work, "midsize"), 40)
    # A project with its own typescript package: the lane mounts its library
    # files where that package keeps them, so printed paths match.
    shutil.copytree(os.path.join(work, "clean"), os.path.join(work, "clean-local-ts"), symlinks=True)
    shutil.copytree(os.path.join(VENDOR, "typescript"), os.path.join(work, "clean-local-ts", "node_modules", "typescript"))
    for name in ("paths-types", "midsize"):
        types = os.path.join(work, name, "node_modules", "@types")
        os.makedirs(types, exist_ok=True)
        shutil.copytree(os.path.join(VENDOR, "types-node"), os.path.join(types, "node"))
        shutil.copytree(os.path.join(VENDOR, "undici-types"), os.path.join(work, name, "node_modules", "undici-types"))


def reference(argv, cwd):
    t0 = time.perf_counter()
    p = subprocess.run(argv, cwd=cwd, capture_output=True, text=True)
    return {"stdout": p.stdout, "stderr": p.stderr, "exit_code": p.returncode, "ms": (time.perf_counter() - t0) * 1000}


class Suite:
    def __init__(self, client, work, browser):
        self.client = client
        self.work = work
        self.browser = browser
        self.results = []

    def check(self, name, fn):
        t0 = time.perf_counter()
        try:
            detail = fn() or {}
            ok = True
        except AssertionError as e:
            ok, detail = False, {"failure": str(e)}
        except Exception as e:
            ok, detail = False, {"failure": "%s: %s" % (type(e).__name__, e), "trace": traceback.format_exc()[-2000:]}
        detail["ms"] = round((time.perf_counter() - t0) * 1000)
        self.results.append(dict(name=name, ok=ok, **detail))
        print("%s %s %s" % ("PASS" if ok else "FAIL", name, "" if ok else detail.get("failure", "")[:3000]), flush=True)

    def lane(self, tool, args, cwd):
        """Run through the front end's own job building and miss handling."""
        response, blobs, root, timing = termios_jit.run_lane(tool, args, cwd, self.client.run_pack, False)
        assert response.get("status") == "ok", "lane status %r %r" % (response.get("status"), response.get("error"))
        return response, blobs, timing

    # --- tsc ---

    def tsc_equal(self, fixture, args, subdir=""):
        cwd = os.path.normpath(os.path.join(self.work, fixture, subdir))
        local = os.path.join(cwd, "node_modules", "typescript", "lib", "tsc.js")
        ref = reference([NODE, local if os.path.exists(local) else TSC] + args, cwd)
        response, _, timing = self.lane("tsc", args, cwd)
        assert response["stdout"] == ref["stdout"], "stdout differs:\n--- tsc\n%s\n--- lane\n%s" % (ref["stdout"][:1500], response["stdout"][:1500])
        assert response["exit_code"] == ref["exit_code"], "exit %r != %r" % (response["exit_code"], ref["exit_code"])
        assert response.get("diagnostics_match_text") in (True, None), "structured diagnostics do not format to the text"
        return {"diagnostics": len(response.get("diagnostics") or []), "lines": ref["stdout"].count("\n"),
                "exit_code": ref["exit_code"], "rounds": timing["rounds"], "files": timing["files"],
                "lane_run_ms": round(response["timing"]["run_ms"]), "node_ms": round(ref["ms"])}

    # --- esbuild ---

    def esbuild_equal(self, fixture, args, outputs=()):
        cwd = os.path.join(self.work, fixture)
        response, blobs, _ = self.lane("esbuild", args, cwd)
        lane_out = {o["p"]: blobs[o["h"]] for o in response.get("outputs") or []}
        for rel in outputs:
            path = os.path.join(cwd, rel)
            if os.path.exists(path):
                os.remove(path)
        ref = reference([NODE, ESBUILD] + args, cwd)
        assert response["stdout"] == ref["stdout"], "stdout differs:\n%s\n---\n%s" % (ref["stdout"][:800], response["stdout"][:800])
        assert response["stderr"] == ref["stderr"], "stderr differs:\n%s\n---\n%s" % (ref["stderr"][:800], response["stderr"][:800])
        assert response["exit_code"] == ref["exit_code"], "exit %r != %r" % (response["exit_code"], ref["exit_code"])
        for rel in outputs:
            path = os.path.join(cwd, rel)
            with open(path, "rb") as f:
                expected = f.read()
            assert lane_out.get(path) == expected, "output %s differs (%d vs %d bytes)" % (rel, len(lane_out.get(path) or b""), len(expected))
        assert set(lane_out) == {os.path.join(cwd, r) for r in outputs}, "unexpected outputs %s" % sorted(lane_out)
        return {"outputs": len(lane_out), "exit_code": ref["exit_code"], "lane_run_ms": round(response["timing"]["run_ms"])}

    # --- protocol ---

    def raw_job(self, fixture, args, tool="tsc", options=None):
        cwd = os.path.join(self.work, fixture)
        fileset, root, opts = termios_jit.build_job(tool, args, cwd)
        opts.update(options or {})
        return {"tool": tool, "args": args, "cwd": cwd, "env": {}, "options": opts,
                "files": fileset.files(), "roots": fileset.roots}, fileset.blobs

    def cache_hit(self):
        request, blobs = self.raw_job("midsize", ["--noEmit", "-p", "."])
        first, _ = self.client.run(request, blobs)
        second, _ = self.client.run(request, blobs)
        assert first["status"] == second["status"] == "ok"
        assert second["timing"]["bytes_sent"] == 0, "second run sent %d bytes" % second["timing"]["bytes_sent"]
        assert first["stdout"] == second["stdout"]
        # The manifest alone, with no contents: the lane answers from its cache.
        response = self.client.run_pack(termios_jit.encode_pack(dict(request, protocol=1, kind="request"), {}))
        header, _ = termios_jit.decode_pack(response)
        assert header["status"] == "ok" and header["stdout"] == first["stdout"]
        return {"first_sent": first["timing"]["bytes_sent"], "warm_run_ms": round(second["timing"]["run_ms"])}

    def need_reply(self):
        request, blobs = self.raw_job("clean", ["--noEmit", "-p", "."])
        self.client.post({"t": "drop-cache"})
        self.client.wait_for({"stats"})
        header, _ = termios_jit.decode_pack(self.client.run_pack(termios_jit.encode_pack(dict(request, protocol=1, kind="request"), {})))
        assert header["status"] == "need" and set(header["missing"]) == set(blobs), header

    def pack_transfer(self):
        request, blobs = self.raw_job("midsize", ["--noEmit", "-p", "."])
        self.client.post({"t": "drop-cache"})
        self.client.wait_for({"stats"})
        header, _ = self.client.run(request, blobs, transfer="pack")
        assert header["status"] == "ok"
        assert header["timing"]["bytes_sent"] > 0

    def timeout(self):
        request, blobs = self.raw_job("midsize", ["--noEmit", "-p", "."], options={"timeout_ms": 30})
        header, _ = self.client.run(request, blobs)
        assert header["status"] == "timeout", header.get("status")
        request, blobs = self.raw_job("clean", ["--noEmit", "-p", "."])
        header, _ = self.client.run(request, blobs)
        assert header["status"] == "ok" and header["exit_code"] == 0, "lane unusable after a timeout"

    def cancel(self):
        request, blobs = self.raw_job("midsize", ["--noEmit", "-p", "."])
        self.client.post({"t": "stop-workers"})
        self.client.wait_for({"stats"})
        self.client.post({"t": "begin", "id": "c1", "tool": "tsc", "args": request["args"], "cwd": request["cwd"],
                          "files": request["files"], "roots": request["roots"], "options": request["options"]})
        need = self.client.wait_for({"need"}, "c1")["h"]
        self.client.post({"t": "data", "id": "c1", "blobs": [{"h": h, "b64": base64.b64encode(blobs[h]).decode()} for h in need]})
        self.client.post({"t": "run", "id": "c1"})
        time.sleep(0.2)
        self.client.post({"t": "cancel", "id": "c1"})
        result = self.client.wait_for({"result"}, "c1")
        assert result["status"] == "cancelled", result["status"]

    def bad_requests(self):
        request, blobs = self.raw_job("clean", ["--noEmit", "-p", "."])
        for files, code in (([{"p": "/a/../b", "s": 1}], "bad-path"), ([{"p": "rel", "s": 1}], "bad-path"),
                            ([{"p": "/x", "s": 1, "h": "zz"}], "bad-hash")):
            self.client.post({"t": "begin", "id": "bad-" + code, "tool": "tsc", "args": [], "cwd": "/", "files": files})
            try:
                self.client.wait_for({"need"}, "bad-" + code)
                raise AssertionError("accepted " + json.dumps(files))
            except lane_host.LaneError as e:
                assert e.code == code, e
        bad = {h: b"tampered" for h in blobs}
        self.client.post({"t": "drop-cache"})
        self.client.wait_for({"stats"})
        try:
            self.client.run(request, bad)
            raise AssertionError("accepted contents that do not match their hash")
        except lane_host.LaneError as e:
            assert e.code == "hash-mismatch", e
        try:
            self.client.run(dict(request, options=dict(request["options"], require_version="5.9")), blobs)
            raise AssertionError("ran despite a version mismatch")
        except lane_host.LaneError as e:
            assert e.code == "version-mismatch", e

    # --- no network ---

    def no_network(self, server, outside):
        probe = """(async () => {
          const target = %(target)s;
          const attempts = {};
          const tryIt = async (name, f) => { try { await f(); attempts[name] = 'allowed'; } catch (e) { attempts[name] = 'blocked'; } };
          await tryIt('page fetch', () => fetch(target + '/page-fetch'));
          await tryIt('page websocket', () => new Promise((ok, no) => { const w = new WebSocket(target.replace('http', 'ws') + '/ws'); w.onopen = ok; w.onerror = no; }));
          await tryIt('page image', () => new Promise((ok, no) => { const i = new Image(); i.onload = ok; i.onerror = no; i.src = target + '/img'; }));
          await tryIt('page script', () => new Promise((ok, no) => { const s = document.createElement('script'); s.onload = ok; s.onerror = no; s.src = target + '/script.js'; document.body.appendChild(s); }));
          // sendBeacon only queues; whether it was sent shows in the server's hits.
          try { navigator.sendBeacon(target + '/beacon', 'x'); } catch (e) {}
          // Tool code runs in a worker created the way the runner creates them.
          const src = `
            const target = ${JSON.stringify(target)};
            const out = {};
            const t = async (n, f) => { try { await f(); out[n] = 'allowed'; } catch (e) { out[n] = 'blocked'; } };
            (async () => {
              await t('worker fetch', () => fetch(target + '/worker-fetch'));
              await t('worker xhr', () => { const x = new XMLHttpRequest(); x.open('GET', target + '/worker-xhr', false); x.send(); });
              await t('worker importScripts', () => importScripts(target + '/import.js'));
              await t('worker websocket', () => new Promise((ok, no) => { const w = new WebSocket(target.replace('http', 'ws') + '/wws'); w.onopen = ok; w.onerror = no; }));
              await t('worker eval', () => (0, eval)('1'));
              await t('worker Function', () => new Function('return 1')());
              await t('worker fetch same origin', () => fetch(%(own)s).then((r) => { if (!r.ok) throw new Error(); }));
              postMessage(out);
            })();`;
          const url = URL.createObjectURL(new Blob([src], { type: 'text/javascript' }));
          const worker = new Worker(url);
          const fromWorker = await new Promise((ok) => { worker.onmessage = (e) => ok(e.data); setTimeout(() => ok({ timeout: true }), 10000); });
          worker.terminate();
          return Object.assign(attempts, fromWorker);
        })()""" % {"target": json.dumps(outside["origin"]), "own": json.dumps(server.origin + "/lane/vfs.js")}
        before = len(outside["hits"])
        attempts = self.browser.evaluate(probe, 60)
        time.sleep(0.5)
        hits = outside["hits"][before:]
        allowed = sorted(k for k, v in attempts.items() if v == "allowed" and k != "worker fetch same origin")
        assert not allowed and not hits, "network reached: %s, server hits: %s" % (allowed, hits)
        assert attempts.get("worker fetch same origin") == "allowed", "the lane's own files must stay reachable"
        return {"attempts": attempts}


def outside_server():
    hits = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            hits.append(self.path)
            self.send_response(200)
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            self.wfile.write(b"x")

        do_POST = do_GET

    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return {"origin": "http://127.0.0.1:%d" % httpd.server_address[1], "hits": hits, "httpd": httpd}


def frontend_unit_tests(results, work):
    def record(name, fn):
        try:
            fn()
            results.append({"name": name, "ok": True})
            print("PASS", name)
        except Exception as e:
            results.append({"name": name, "ok": False, "failure": repr(e)})
            print("FAIL", name, repr(e))

    root = os.path.join(work, "outputs-root")
    os.makedirs(os.path.join(root, "dist"))
    outside_dir = os.path.join(work, "elsewhere")
    os.makedirs(outside_dir)
    os.symlink(outside_dir, os.path.join(root, "escape"))

    def paths():
        ok = termios_jit.safe_output_path
        assert ok(root + "/dist/a.js", root) == root + "/dist/a.js"
        assert ok(root + "/new/dir/a.js", root) == root + "/new/dir/a.js"
        for bad in (root + "/../x.js", "/etc/passwd", root + "/dist/../../x", "relative.js", root + "/escape/x.js",
                    root + "/escape/sub/x.js", root, root + "/dist/./a.js", root + "x/a.js", root + "/a\0b"):
            assert ok(bad, root) is None, bad

    def writes():
        data = b"export {};\n"
        h = hashlib.sha256(data).hexdigest()
        termios_jit.write_outputs({"outputs": [{"p": root + "/dist/out.js", "h": h}]}, {h: data}, root)
        assert open(root + "/dist/out.js", "rb").read() == data
        try:
            termios_jit.write_outputs({"outputs": [{"p": root + "/escape/evil.js", "h": h}]}, {h: data}, root)
            raise AssertionError("wrote through a symbolic link out of the project")
        except termios_jit.LaneRefused:
            pass
        assert not os.path.exists(os.path.join(outside_dir, "evil.js"))
        try:
            termios_jit.write_outputs({"outputs": [{"p": root + "/dist/x.js", "h": h}]}, {h: b"other"}, root)
            raise AssertionError("accepted corrupt contents")
        except termios_jit.LaneRefused:
            pass

    def pack_roundtrip():
        blobs = {hashlib.sha256(b).hexdigest(): b for b in (b"", b"a", os.urandom(70000))}
        data = termios_jit.encode_pack({"kind": "x", "n": 1}, blobs)
        header, back = termios_jit.decode_pack(data)
        assert back == blobs and header["n"] == 1
        script = ("const P=require(%s);const fs=require('fs');const d=P.decodePack(fs.readFileSync(0));"
                  "process.stdout.write(Buffer.from(P.encodePack(d.header,d.blobs)))") % json.dumps(os.path.join(BUNDLE, "lane", "pack.js"))
        again = subprocess.run([NODE, "-e", script], input=data, capture_output=True, check=True).stdout
        assert termios_jit.decode_pack(again)[1] == blobs

    def fallback():
        project = os.path.join(work, "fallback")
        os.makedirs(os.path.join(project, "node_modules", ".bin"))
        fake = os.path.join(project, "node_modules", ".bin", "tsc")
        with open(fake, "w") as f:
            f.write("#!/bin/sh\necho local tsc \"$@\"\nexit 3\n")
        os.chmod(fake, 0o755)
        env = dict(os.environ, TERMIOS_JIT_TRANSPORT="http://127.0.0.1:9/")
        p = subprocess.run([FRONT_END, "tsc", "--noEmit"], cwd=project, env=env,
                           capture_output=True, text=True)
        assert p.returncode == 3 and p.stdout.strip() == "local tsc --noEmit", (p.returncode, p.stdout, p.stderr)
        p = subprocess.run([FRONT_END, "tsc"], cwd=project,
                           env=dict(env, TERMIOS_JIT_FALLBACK="0"), capture_output=True, text=True)
        assert p.returncode == 69, p.returncode

    record("front end: output path validation", paths)
    record("front end: writes outputs only inside the project", writes)
    record("front end: TLP1 pack round trip (Python and JavaScript)", pack_roundtrip)
    record("front end: falls back to the local tool", fallback)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--browser", default=os.environ.get("LANE_BROWSER", "chromium"))
    parser.add_argument("--report")
    parser.add_argument("--only")
    parser.add_argument("--no-csp-header", action="store_true",
                        help="serve without the CSP header: the page's own policy must hold alone")
    args = parser.parse_args()
    work = os.path.realpath(tempfile.mkdtemp(prefix="lane-tests-"))
    os.environ["XDG_CACHE_HOME"] = os.path.join(work, "cache")
    prepare(work)
    results = []
    frontend_unit_tests(results, work)
    server = lane_host.LaneServer(csp_header=not args.no_csp_header)
    outside = outside_server()
    browser = open_browser(args.browser)
    try:
        client = lane_host.LaneClient(browser, server)
        suite = Suite(client, work, browser)
        suite.results = results
        print("engine:", browser.version, "|", client.ready.get("engine"), flush=True)
        tests = [
            ("tsc clean", lambda: suite.tsc_equal("clean", ["--noEmit", "-p", "tsconfig.json"])),
            ("tsc errors across files (extends, include/exclude, jsx)", lambda: suite.tsc_equal("errors", ["--noEmit", "-p", "."])),
            ("tsc paths, @types/node, exports, symlinked package", lambda: suite.tsc_equal("paths-types", ["--noEmit", "-p", "tsconfig.json"])),
            ("tsc config outside the project, allowJs file fetched on demand", lambda: suite.tsc_equal("outside", ["-p", "."], "proj")),
            ("tsc mid-sized project (410 files)", lambda: suite.tsc_equal("midsize", ["--noEmit", "-p", "."])),
            ("tsc --listFilesOnly with the project's own typescript", lambda: suite.tsc_equal("clean-local-ts", ["--listFilesOnly", "-p", "."])),
            ("tsc --version", lambda: suite.tsc_equal("clean", ["--version"])),
            ("tsc --showConfig", lambda: suite.tsc_equal("errors", ["--showConfig"])),
            ("tsc emit (outDir, declarations)", lambda: suite.tsc_equal("clean", ["-p", ".", "--noEmit", "false", "--outDir", "out", "--declaration"])),
            ("esbuild bundle with sourcemap", lambda: suite.esbuild_equal("esbuild-app", ["src/index.ts", "--bundle", "--format=esm", "--outfile=dist/out.js", "--sourcemap", "--log-level=warning"], ["dist/out.js", "dist/out.js.map"])),
            ("esbuild minified bundle to stdout", lambda: suite.esbuild_equal("esbuild-app", ["src/index.ts", "--bundle", "--minify", "--target=es2018", "--log-level=warning"])),
            ("esbuild error report", lambda: suite.esbuild_equal("esbuild-app", ["src/broken.ts", "--bundle", "--log-level=warning"])),
            ("esbuild transpile many files", lambda: suite.esbuild_equal("midsize", ["src/core/schema.ts", "src/core/http.ts", "--outdir=build", "--format=cjs", "--log-level=warning"], ["build/schema.js", "build/http.js"])),
            ("esbuild mid-sized bundle", lambda: suite.esbuild_equal("midsize", ["src/main.ts", "--bundle", "--platform=node", "--outfile=dist/main.js", "--log-level=warning"], ["dist/main.js"])),
            ("protocol: content cache, manifest-only request", suite.cache_hit),
            ("protocol: need reply lists missing contents", suite.need_reply),
            ("protocol: binary pack transfer", suite.pack_transfer),
            ("protocol: time limit stops the tool", suite.timeout),
            ("protocol: cancellation", suite.cancel),
            ("protocol: rejects bad paths, hashes, contents, versions", suite.bad_requests),
            ("security: no network from page or tool worker", lambda: suite.no_network(server, outside)),
        ]
        only = set(args.only.split(",")) if args.only else None
        for name, fn in tests:
            if only and not any(o in name for o in only):
                continue
            suite.check(name, fn)
        engine = {"browser": browser.version, "user_agent": client.ready.get("engine"), "kind": args.browser,
                  "csp_header": not args.no_csp_header}
    finally:
        browser.close()
        server.close()
    failed = [r for r in results if not r["ok"]]
    report = {"engine": engine, "results": results, "passed": len(results) - len(failed), "failed": len(failed)}
    if args.report:
        os.makedirs(os.path.dirname(os.path.abspath(args.report)), exist_ok=True)
        with open(args.report, "w") as f:
            json.dump(report, f, indent=1)
    print("%d passed, %d failed" % (report["passed"], report["failed"]))
    shutil.rmtree(work, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
