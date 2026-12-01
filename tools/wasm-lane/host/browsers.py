"""Thin browser drivers for the lane's test host, Python standard library only.

Each driver offers navigate(url), evaluate(expression, timeout) -> JSON value
(a returned Promise is awaited) and close(). Two kinds:

  CDP        Chromium or Chrome started with --remote-debugging-port, driven
             over the DevTools protocol on a WebSocket.
  WebDriver  any W3C WebDriver server: safaridriver for Safari (WebKit),
             chromedriver for Chrome.

The app replaces all of this with WKWebView's callAsyncJavaScript and a
WKScriptMessageHandler; the page code is the same.
"""
import base64
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import urllib.request


class BrowserError(Exception):
    pass


# --- Minimal WebSocket client (RFC 6455), enough for the DevTools protocol ---

class WebSocket:
    def __init__(self, url, timeout=30):
        if not url.startswith("ws://"):
            raise BrowserError("only ws:// URLs are supported: " + url)
        rest = url[5:]
        hostport, _, path = rest.partition("/")
        host, _, port = hostport.partition(":")
        self.sock = socket.create_connection((host, int(port or 80)), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        request = ("GET /%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n") % (path, hostport, key)
        self.sock.sendall(request.encode())
        response = b""
        while b"\r\n\r\n" not in response:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise BrowserError("WebSocket handshake failed")
            response += chunk
        head, _, self.buffer = response.partition(b"\r\n\r\n")
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise BrowserError("WebSocket upgrade refused: " + head.split(b"\r\n")[0].decode(errors="replace"))

    def send(self, text):
        payload = text.encode()
        header = bytearray([0x81])
        n = len(payload)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", n)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", n)
        mask = os.urandom(4)
        header += mask
        masked = bytearray(payload)
        # XOR in 8-byte words for speed on large messages.
        word = int.from_bytes(mask * 2, "little")
        full = len(masked) - len(masked) % 8
        if full:
            ints = memoryview(masked)[:full].cast("Q")
            for i in range(len(ints)):
                ints[i] ^= word
        for i in range(full, len(masked)):
            masked[i] ^= mask[i % 4]
        self.sock.sendall(bytes(header) + bytes(masked))

    def _read(self, n):
        while len(self.buffer) < n:
            chunk = self.sock.recv(max(65536, n - len(self.buffer)))
            if not chunk:
                raise BrowserError("WebSocket closed")
            self.buffer += chunk
        data, self.buffer = self.buffer[:n], self.buffer[n:]
        return data

    def recv(self):
        message = b""
        while True:
            b0, b1 = self._read(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            if b1 & 0x80:
                mask = self._read(4)
                data = bytes(c ^ mask[i % 4] for i, c in enumerate(self._read(n)))
            else:
                data = self._read(n)
            opcode = b0 & 0x0F
            if opcode == 0x8:
                raise BrowserError("WebSocket closed by peer")
            if opcode in (0x9, 0xA):
                continue
            message += data
            if b0 & 0x80:
                return message.decode()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def find_chromium():
    for name in (os.environ.get("LANE_CHROMIUM"), "chromium", "chromium-browser", "google-chrome",
                 "google-chrome-stable", "chrome"):
        if name and shutil.which(name):
            return shutil.which(name)
    mac = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
    if os.path.exists(mac):
        return mac
    raise BrowserError("no Chromium or Chrome found (set LANE_CHROMIUM)")


class CDPBrowser:
    name = "chromium"

    def __init__(self, binary=None, headless=True, extra_args=()):
        self.binary = binary or find_chromium()
        self.profile = tempfile.mkdtemp(prefix="lane-chromium-")
        args = [self.binary, "--remote-debugging-port=0", "--user-data-dir=" + self.profile,
                "--no-first-run", "--no-default-browser-check", "--disable-extensions",
                "--disable-background-networking", "--disable-sync", "--disable-component-update",
                "--metrics-recording-only", "--disable-default-apps", "--mute-audio",
                "--disable-background-timer-throttling", "--disable-renderer-backgrounding",
                # Without a keyring Chromium can wait forever for its cookie key.
                "--password-store=basic", "--use-mock-keychain"]
        if headless:
            args.append("--headless=new")
        if os.environ.get("LANE_CHROMIUM_NO_SANDBOX") == "1":
            args.append("--no-sandbox")
        args += list(extra_args) + ["about:blank"]
        self.process = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        port_file = os.path.join(self.profile, "DevToolsActivePort")
        deadline = time.time() + 30
        while not os.path.exists(port_file) or os.path.getsize(port_file) == 0:
            if time.time() > deadline or self.process.poll() is not None:
                raise BrowserError("Chromium did not start")
            time.sleep(0.05)
        time.sleep(0.1)
        port = int(open(port_file).read().split()[0])
        targets = json.load(urllib.request.urlopen("http://127.0.0.1:%d/json/list" % port, timeout=10))
        page = next(t for t in targets if t.get("type") == "page")
        self.ws = WebSocket(page["webSocketDebuggerUrl"])
        self.next_id = 0
        with urllib.request.urlopen("http://127.0.0.1:%d/json/version" % port, timeout=10) as r:
            self.version = json.load(r).get("Browser", "chromium")
        self.call("Runtime.enable")
        self.call("Page.enable")

    def call(self, method, params=None, timeout=None):
        self.next_id += 1
        my_id = self.next_id
        self.ws.sock.settimeout(timeout)
        self.ws.send(json.dumps({"id": my_id, "method": method, "params": params or {}}))
        while True:
            message = json.loads(self.ws.recv())
            if message.get("id") == my_id:
                if "error" in message:
                    raise BrowserError("%s: %s" % (method, message["error"].get("message")))
                return message.get("result", {})
            if message.get("method") == "Runtime.exceptionThrown" and os.environ.get("LANE_DEBUG"):
                print("page exception:", message["params"]["exceptionDetails"].get("text"))
            if message.get("method") == "Runtime.consoleAPICalled" and os.environ.get("LANE_DEBUG"):
                print("console:", [a.get("value") for a in message["params"]["args"]])

    def navigate(self, url):
        self.call("Page.navigate", {"url": url})
        deadline = time.time() + 30
        while time.time() < deadline:
            try:
                if self.evaluate("document.documentElement.dataset.laneReady === '1'", 10):
                    return
            except BrowserError:
                pass
            time.sleep(0.05)
        raise BrowserError("the runner page did not load")

    def evaluate(self, expression, timeout=600):
        result = self.call("Runtime.evaluate", {
            "expression": expression, "awaitPromise": True, "returnByValue": True,
        }, timeout=timeout)
        if "exceptionDetails" in result:
            details = result["exceptionDetails"]
            text = details.get("exception", {}).get("description") or details.get("text")
            raise BrowserError("page exception: " + str(text))
        return result.get("result", {}).get("value")

    def close(self):
        try:
            self.ws.close()
        finally:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
            shutil.rmtree(self.profile, ignore_errors=True)


class WebDriverBrowser:
    """W3C WebDriver client. kind: 'safari' (safaridriver) or 'chrome' (chromedriver)."""

    def __init__(self, kind="safari", driver=None, headless=True):
        self.name = kind
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        if kind == "safari":
            command = [driver or "safaridriver", "-p", str(port)]
            capabilities = {"browserName": "safari"}
        else:
            binary = driver or shutil.which("chromedriver") or os.path.join(
                os.environ.get("CHROMEWEBDRIVER", ""), "chromedriver")
            command = [binary, "--port=%d" % port]
            args = ["--headless=new", "--no-first-run"] if headless else []
            if os.environ.get("LANE_CHROMIUM_NO_SANDBOX") == "1":
                args.append("--no-sandbox")
            capabilities = {"browserName": "chrome", "goog:chromeOptions": {"args": args}}
        self.process = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.base = "http://127.0.0.1:%d" % port
        deadline = time.time() + 30
        while True:
            try:
                status = self._request("GET", "/status")
                if status.get("ready", True):
                    break
            except (OSError, BrowserError):
                pass
            if time.time() > deadline or self.process.poll() is not None:
                raise BrowserError("WebDriver server did not start: " + " ".join(command))
            time.sleep(0.1)
        session = self._request("POST", "/session", {"capabilities": {"alwaysMatch": capabilities}})
        self.session = session["sessionId"]
        caps = session.get("capabilities", {})
        self.version = "%s %s" % (caps.get("browserName", kind), caps.get("browserVersion", ""))
        self._request("POST", "/session/%s/timeouts" % self.session, {"script": 3600000, "pageLoad": 60000})

    def _request(self, method, path, body=None, timeout=3700):
        data = json.dumps(body).encode() if body is not None else None
        request = urllib.request.Request(self.base + path, data=data, method=method,
                                         headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                payload = json.load(response)
        except urllib.error.HTTPError as e:
            payload = json.load(e)
            raise BrowserError("WebDriver %s %s: %s" % (method, path, payload.get("value", {}).get("message")))
        return payload.get("value", payload)

    def navigate(self, url):
        self._request("POST", "/session/%s/url" % self.session, {"url": url})
        deadline = time.time() + 30
        while time.time() < deadline:
            if self.evaluate("document.documentElement.dataset.laneReady === '1'", 10):
                return
            time.sleep(0.1)
        raise BrowserError("the runner page did not load")

    def evaluate(self, expression, timeout=600):
        script = ("const done = arguments[arguments.length - 1];"
                  "Promise.resolve().then(() => (%s)).then((v) => done({ok: v === undefined ? null : v}),"
                  " (e) => done({error: String(e && e.stack || e)}));") % expression
        value = self._request("POST", "/session/%s/execute/async" % self.session,
                              {"script": script, "args": []}, timeout=timeout + 30)
        if isinstance(value, dict) and "error" in value:
            raise BrowserError("page exception: " + value["error"])
        return value.get("ok") if isinstance(value, dict) else value

    def close(self):
        try:
            self._request("DELETE", "/session/%s" % self.session, timeout=30)
        except Exception:
            pass
        self.process.terminate()
        try:
            self.process.wait(10)
        except subprocess.TimeoutExpired:
            self.process.kill()


def open_browser(kind):
    """kind: chromium (CDP), chrome-webdriver, safari."""
    if kind in ("chromium", "cdp"):
        return CDPBrowser()
    if kind == "chrome-webdriver":
        return WebDriverBrowser("chrome")
    if kind == "safari":
        return WebDriverBrowser("safari")
    raise BrowserError("unknown browser kind: " + kind)
