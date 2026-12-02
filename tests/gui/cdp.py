"""Drive headless Chromium over the DevTools protocol with the standard library.

  cdp.py PORT URL OUT.png [--wait S] [--sample S] [--json OUT.json]

Opens URL in the first page target of a Chromium started with
--remote-debugging-port=PORT, waits up to --wait seconds until the page has a
canvas with drawn pixels (the noVNC viewer once connected), samples the canvas
for --sample seconds to count how often its content changes, then saves a
screenshot. Prints a JSON summary.
"""
import base64
import http.client
import json
import os
import socket
import struct
import sys
import time


class WebSocket:
    def __init__(self, url):
        assert url.startswith("ws://")
        hostport, path = url[5:].split("/", 1)
        host, port = hostport.split(":")
        self.sock = socket.create_connection((host, int(port)), timeout=60)
        key = base64.b64encode(os.urandom(16)).decode()
        req = ("GET /%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n") % (path, hostport, key)
        self.sock.sendall(req.encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise OSError("websocket handshake closed")
            resp += chunk
        head, self.buf = resp.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise OSError("websocket handshake failed: %r" % head[:200])

    def send(self, text):
        data = text.encode()
        mask = os.urandom(4)
        n = len(data)
        if n < 126:
            hdr = struct.pack(">BB", 0x81, 0x80 | n)
        elif n < 65536:
            hdr = struct.pack(">BBH", 0x81, 0x80 | 126, n)
        else:
            hdr = struct.pack(">BBQ", 0x81, 0x80 | 127, n)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        self.sock.sendall(hdr + mask + masked)

    def _recv(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise OSError("websocket closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self):
        parts = []
        while True:
            b0, b1 = self._recv(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._recv(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._recv(8))[0]
            if b1 & 0x80:
                mask = self._recv(4)
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(self._recv(n)))
            else:
                payload = self._recv(n)
            parts.append(payload)
            if b0 & 0x80:
                return b"".join(parts).decode("utf-8", "replace")


class CDP:
    def __init__(self, port):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        conn.request("GET", "/json/list")
        targets = json.loads(conn.getresponse().read())
        page = next(t for t in targets if t.get("type") == "page")
        self.ws = WebSocket(page["webSocketDebuggerUrl"])
        self.next_id = 0

    def call(self, method, **params):
        self.next_id += 1
        my_id = self.next_id
        self.ws.send(json.dumps({"id": my_id, "method": method, "params": params}))
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("id") == my_id:
                if "error" in msg:
                    raise RuntimeError("%s: %s" % (method, msg["error"]))
                return msg.get("result", {})

    def evaluate(self, expr, await_promise=False):
        r = self.call("Runtime.evaluate", expression=expr, returnByValue=True, awaitPromise=await_promise)
        return r.get("result", {}).get("value")


CANVAS_DRAWN = """(() => {
  const c = document.querySelector('canvas');
  if (!c || c.width < 16 || c.height < 16) return 0;
  const d = c.getContext('2d').getImageData(0, 0, c.width, c.height).data;
  const seen = new Set();
  for (let i = 0; i < d.length; i += 4 * 61) seen.add((d[i] << 16) | (d[i + 1] << 8) | d[i + 2]);
  return seen.size;
})()"""

CANVAS_CHANGES = """new Promise(resolve => {
  const c = document.querySelector('canvas');
  const ctx = c.getContext('2d');
  let last = null, changes = 0, samples = 0;
  const t0 = performance.now();
  const id = setInterval(() => {
    const d = ctx.getImageData(0, 0, c.width, c.height).data;
    let h = 0;
    for (let i = 0; i < d.length; i += 4 * 13) h = (h * 31 + d[i] + d[i + 1] * 7 + d[i + 2] * 13) | 0;
    if (last !== null && h !== last) changes++;
    last = h; samples++;
    if (performance.now() - t0 > %d) { clearInterval(id); resolve({changes, samples, width: c.width, height: c.height}); }
  }, 50);
})"""


def main():
    port, url, out = int(sys.argv[1]), sys.argv[2], sys.argv[3]
    args = sys.argv[4:]
    wait = float(args[args.index("--wait") + 1]) if "--wait" in args else 60.0
    sample = float(args[args.index("--sample") + 1]) if "--sample" in args else 10.0
    result = {"url": url}
    try:
        cdp = CDP(port)
        cdp.call("Page.enable")
        t0 = time.monotonic()
        cdp.call("Page.navigate", url=url)
        drawn = 0
        while time.monotonic() - t0 < wait:
            drawn = cdp.evaluate(CANVAS_DRAWN) or 0
            if drawn >= 3:
                break
            time.sleep(0.5)
        result["first_paint_s"] = round(time.monotonic() - t0, 2) if drawn >= 3 else None
        result["canvas_colours_sampled"] = drawn
        if drawn >= 3 and sample > 0:
            result["canvas_changes"] = cdp.evaluate(CANVAS_CHANGES % int(sample * 1000), await_promise=True)
        result["title"] = cdp.evaluate("document.title")
        shot = cdp.call("Page.captureScreenshot", format="png")
        with open(out, "wb") as f:
            f.write(base64.b64decode(shot["data"]))
        result["png"] = out
        status = 0 if drawn >= 3 else 1
    except Exception as e:  # report every failure as data
        result["error"] = "%s: %s" % (type(e).__name__, e)
        status = 1
    text = json.dumps(result)
    print(text)
    if "--json" in args:
        with open(args[args.index("--json") + 1], "w") as f:
            f.write(text + "\n")
    return status


if __name__ == "__main__":
    sys.exit(main())
