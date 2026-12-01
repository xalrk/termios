#!/usr/bin/env python3
"""Test host for the JIT lane: serves the runner page, drives a browser and
runs jobs through the page's message protocol. Python standard library only.

  lane_host.py serve [--browser chromium|chrome-webdriver|safari] [--bridge-port N]
      Start the page in a browser and accept TLP1 job requests on
      http://127.0.0.1:N/job (the test transport for termios-jit). Prints
      the bridge URL on its first line.
  lane_host.py client URL REQUEST RESPONSE
      Send one TLP1 request file to a running bridge and write the response
      file: the same interface as the app's `termios jit-exec`.

The page itself is served from a second, separate origin, so the bridge is
out of the page's reach under its Content-Security-Policy.
"""
import argparse
import http.server
import json
import mimetypes
import os
import sys
import threading
import time
import urllib.request
import uuid
import base64

HERE = os.path.dirname(os.path.abspath(__file__))
LANE = os.path.dirname(HERE)
sys.path.insert(0, LANE)
sys.path.insert(0, HERE)

import termios_jit  # noqa: E402  (pack format and file collection)
from browsers import open_browser, BrowserError  # noqa: E402


class LaneError(Exception):
    def __init__(self, code, message):
        super().__init__("%s: %s" % (code, message))
        self.code = code

CSP = ("default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; worker-src blob:; connect-src 'self'; "
       "style-src 'none'; img-src 'none'; font-src 'none'; media-src 'none'; object-src 'none'; "
       "frame-src 'none'; manifest-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'")
TYPES = {".js": "text/javascript; charset=utf-8", ".html": "text/html; charset=utf-8",
         ".json": "application/json", ".wasm": "application/wasm", ".ts": "text/plain; charset=utf-8"}


class LaneServer:
    """Serves the runner page, its scripts and the vendored files listed in
    vendor/index.json, read-only, plus job packs registered for one fetch."""

    def __init__(self, csp_header=True, isolate=False):
        self.packs = {}
        self.hits = []
        self.allowed = self._allowed_files()
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                path = self.path.split("?", 1)[0].lstrip("/")
                server.hits.append(path)
                if path.startswith("jobs/") and path in server.packs:
                    body, ctype = server.packs.pop(path), "application/octet-stream"
                elif path in server.allowed:
                    with open(os.path.join(LANE, path), "rb") as f:
                        body = f.read()
                    ctype = TYPES.get(os.path.splitext(path)[1], "application/octet-stream")
                else:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Content-Type-Options", "nosniff")
                if csp_header:
                    self.send_header("Content-Security-Policy", CSP)
                if isolate:
                    self.send_header("Cross-Origin-Opener-Policy", "same-origin")
                    self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
                    self.send_header("Cross-Origin-Resource-Policy", "same-origin")
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                self.send_error(405)

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.origin = "http://127.0.0.1:%d" % self.port
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    @staticmethod
    def _allowed_files():
        allowed = {"runner.html", "vendor/index.json"}
        for sub in ("lane", "adapters"):
            for name in os.listdir(os.path.join(LANE, sub)):
                if name.endswith(".js"):
                    allowed.add(sub + "/" + name)
        index_path = os.path.join(LANE, "vendor", "index.json")
        if os.path.exists(index_path):
            with open(index_path) as f:
                index = json.load(f)
            for pkg in index["packages"].values():
                if pkg.get("group") == "lane":
                    for entry in pkg["files"]:
                        allowed.add("vendor/%s/%s" % (pkg["dest"], entry["path"]))
        return allowed

    def add_pack(self, data):
        path = "jobs/%s.pack" % uuid.uuid4().hex
        self.packs[path] = data
        return path

    def close(self):
        self.httpd.shutdown()


class LaneClient:
    """Runs jobs through the page protocol over a browser driver's evaluate()."""

    CHUNK = 4 << 20

    def __init__(self, browser, server):
        self.browser = browser
        self.server = server
        self.pending = []
        browser.navigate(server.origin + "/runner.html")
        self.ready = self.request({"t": "hello"}, "ready")

    def post(self, message):
        self.browser.evaluate("termiosLane.post(%s)" % json.dumps(message))

    def drain(self, wait_ms=1000):
        return self.browser.evaluate("termiosLane.drain(%d)" % wait_ms, timeout=wait_ms / 1000 + 120) or []

    def wait_for(self, kinds, job_id=None, timeout=3600, sink=None):
        deadline = time.time() + timeout
        while time.time() < deadline:
            while self.pending:
                message = self.pending.pop(0)
                if job_id is not None and message.get("id") not in (job_id, None):
                    continue
                if message["t"] in kinds:
                    return message
                if message["t"] == "error":
                    raise LaneError(message.get("code"), message.get("message"))
                if sink:
                    sink(message)
            self.pending.extend(self.drain())
        raise BrowserError("timed out waiting for " + "/".join(kinds))

    def request(self, message, kind):
        self.post(message)
        return self.wait_for({kind})

    def run(self, request, blobs, transfer="inline", progress=None):
        """request: TLP1 request header (tool, args, cwd, env, options, files,
        roots). blobs: dict sha256 -> bytes. Returns (response header, output
        blobs dict) in the TLP1 response shape."""
        job_id = uuid.uuid4().hex[:12]
        t0 = time.perf_counter()
        begin = {"t": "begin", "id": job_id, "tool": request["tool"], "args": request["args"],
                 "cwd": request["cwd"], "env": request.get("env", {}), "files": request["files"],
                 "roots": request.get("roots") or [request["cwd"]], "options": request.get("options", {})}
        self.post(begin)
        need = self.wait_for({"need"}, job_id)["h"]
        t_need = time.perf_counter()
        missing = [h for h in need if h not in blobs]
        if missing:
            self.post({"t": "cancel", "id": job_id})
            self.wait_for({"result"}, job_id, timeout=60)
            return {"protocol": 1, "kind": "response", "status": "need", "missing": missing}, {}
        sent = 0
        if transfer == "pack" and need:
            pack = termios_jit.encode_pack({"kind": "data"}, {h: blobs[h] for h in need})
            sent = len(pack)
            self.post({"t": "pack", "id": job_id, "url": self.server.add_pack(pack)})
        else:
            batch, size = [], 0
            for h in need:
                batch.append({"h": h, "b64": base64.b64encode(blobs[h]).decode()})
                size += len(blobs[h])
                sent += len(blobs[h])
                if size >= self.CHUNK:
                    self.post({"t": "data", "id": job_id, "blobs": batch})
                    batch, size = [], 0
            if batch:
                self.post({"t": "data", "id": job_id, "blobs": batch})
        t_sent = time.perf_counter()
        self.post({"t": "run", "id": job_id})
        outputs = {}

        def sink(message):
            if message["t"] == "out":
                for f in message["files"]:
                    outputs[f["h"]] = base64.b64decode(f["b64"])
            elif message["t"] == "progress" and progress:
                progress(message)
            elif message["t"] == "need":
                raise BrowserError("lane still needs %d blobs" % len(message["h"]))

        result = self.wait_for({"result"}, job_id, sink=sink)
        t_done = time.perf_counter()
        header = {"protocol": 1, "kind": "response"}
        header.update({k: v for k, v in result.items() if k not in ("t", "id")})
        header.setdefault("timing", {})
        header["timing"].update({
            "host_need_ms": (t_need - t0) * 1000, "host_send_ms": (t_sent - t_need) * 1000,
            "host_run_ms": (t_done - t_sent) * 1000, "host_total_ms": (t_done - t0) * 1000,
            "bytes_sent": sent, "transfer": transfer})
        header["engine"] = self.ready.get("engine")
        return header, outputs

    def run_pack(self, request_bytes, transfer="inline"):
        header, blobs = termios_jit.decode_pack(request_bytes)
        response, outputs = self.run(header, blobs, transfer)
        return termios_jit.encode_pack(response, outputs)


def serve(args):
    server = LaneServer(csp_header=not args.no_csp_header, isolate=args.isolate)
    browser = open_browser(args.browser)
    client = LaneClient(browser, server)
    lock = threading.Lock()

    class Bridge(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_POST(self):
            if self.path != "/job":
                self.send_error(404)
                return
            body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
            try:
                with lock:
                    data = client.run_pack(body, transfer=args.transfer)
            except Exception as e:  # reported to the caller as a lane error
                code = e.code if isinstance(e, LaneError) else "lane-failed"
                data = termios_jit.encode_pack({"protocol": 1, "kind": "response", "status": "error",
                                                "error": {"code": code, "message": str(e)}}, {})
            status = 200
            self.send_response(status)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            body = json.dumps({"ready": client.ready, "browser": browser.version}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(body)

    bridge = http.server.ThreadingHTTPServer(("127.0.0.1", args.bridge_port), Bridge)
    print("http://127.0.0.1:%d" % bridge.server_address[1], flush=True)
    try:
        bridge.serve_forever()
    finally:
        browser.close()
        server.close()


def client_main(args):
    with open(args.request, "rb") as f:
        body = f.read()
    request = urllib.request.Request(args.url.rstrip("/") + "/job", data=body, method="POST",
                                     headers={"Content-Type": "application/octet-stream"})
    try:
        with urllib.request.urlopen(request, timeout=args.timeout) as response:
            data = response.read()
    except OSError as e:
        print("lane unavailable: %s" % e, file=sys.stderr)
        return 69
    tmp = args.response + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, args.response)
    return 0


def main():
    parser = argparse.ArgumentParser(description="JIT lane test host")
    sub = parser.add_subparsers(dest="command", required=True)
    s = sub.add_parser("serve")
    s.add_argument("--browser", default=os.environ.get("LANE_BROWSER", "chromium"))
    s.add_argument("--bridge-port", type=int, default=0)
    s.add_argument("--transfer", choices=("inline", "pack"), default="inline")
    s.add_argument("--no-csp-header", action="store_true")
    s.add_argument("--isolate", action="store_true",
                   help="send cross-origin isolation headers (for trying SharedArrayBuffer)")
    c = sub.add_parser("client")
    c.add_argument("url")
    c.add_argument("request")
    c.add_argument("response")
    c.add_argument("--timeout", type=float, default=3600)
    args = parser.parse_args()
    if args.command == "serve":
        return serve(args)
    return client_main(args)


if __name__ == "__main__":
    sys.exit(main() or 0)
