"""Minimal RFB (VNC) client using only the Python standard library.

  rfb.py capture HOST PORT OUT.png [--password P] [--timeout S] [--json OUT.json]
      Connect, complete the handshake (security None or VNC authentication),
      request framebuffer updates until the frame is non-blank or the timeout
      passes, and save it as a PNG. Prints a JSON summary: size, desktop name,
      distinct colours, non-background share, bounding box of pure magenta
      (#ff00ff) pixels, handshake and first-frame times.

  rfb.py measure HOST PORT [--password P] [--seconds S] [--keys N]
                 [--region X,Y,W,H] [--json OUT.json]
      Keep requesting incremental updates for S seconds and report the update
      count and intervals (an animation such as xclock -update 1 shows as one
      update per second when the server keeps up). Then move the pointer into
      REGION, type N keys and report the time from each KeyEvent to the first
      update that touches REGION (input-to-screen latency).

  rfb.py selftest
      Check the DES implementation against a published test vector.
"""
import json
import socket
import struct
import sys
import time
import zlib

# ---------------------------------------------------------------- DES (for VNC authentication only)
_PC1 = [57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43, 35, 27, 19, 11, 3, 60, 52, 44, 36,
        63, 55, 47, 39, 31, 23, 15, 7, 62, 54, 46, 38, 30, 22, 14, 6, 61, 53, 45, 37, 29, 21, 13, 5, 28, 20, 12, 4]
_PC2 = [14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4, 26, 8, 16, 7, 27, 20, 13, 2,
        41, 52, 31, 37, 47, 55, 30, 40, 51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32]
_SHIFTS = [1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1]
_IP = [58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22, 14, 6,
       64, 56, 48, 40, 32, 24, 16, 8, 57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35, 27, 19, 11, 3,
       61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7]
_FP = [40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22, 62, 30,
       37, 5, 45, 13, 53, 21, 61, 29, 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
       34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25]
_E = [32, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17,
      16, 17, 18, 19, 20, 21, 20, 21, 22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1]
_P = [16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10, 2, 8, 24, 14, 32, 27, 3, 9, 19, 13, 30, 6, 22, 11, 4, 25]
_S = [
    [14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
     4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13],
    [15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9],
    [10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
     13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12],
    [7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
     10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14],
    [2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
     4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3],
    [12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
     9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13],
    [4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
     1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12],
    [13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
     7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11],
]


def _perm(v, table, width):
    out = 0
    for pos in table:
        out = (out << 1) | ((v >> (width - pos)) & 1)
    return out


def des_encrypt_block(key8, block8):
    k = _perm(int.from_bytes(key8, "big"), _PC1, 64)
    c, d = k >> 28, k & 0xFFFFFFF
    subkeys = []
    for s in _SHIFTS:
        c = ((c << s) | (c >> (28 - s))) & 0xFFFFFFF
        d = ((d << s) | (d >> (28 - s))) & 0xFFFFFFF
        subkeys.append(_perm((c << 28) | d, _PC2, 56))
    v = _perm(int.from_bytes(block8, "big"), _IP, 64)
    left, right = v >> 32, v & 0xFFFFFFFF
    for sk in subkeys:
        x = _perm(right, _E, 32) ^ sk
        y = 0
        for i in range(8):
            six = (x >> (42 - 6 * i)) & 0x3F
            row = ((six & 0x20) >> 4) | (six & 1)
            col = (six >> 1) & 0xF
            y = (y << 4) | _S[i][row * 16 + col]
        left, right = right, left ^ _perm(y, _P, 32)
    return _perm((right << 32) | left, _FP, 64).to_bytes(8, "big")


def vnc_auth_response(password, challenge):
    key = (password.encode("latin-1") + b"\0" * 8)[:8]
    # VNC uses each key byte with its bits reversed.
    key = bytes(int("{:08b}".format(b)[::-1], 2) for b in key)
    return des_encrypt_block(key, challenge[:8]) + des_encrypt_block(key, challenge[8:16])


# ---------------------------------------------------------------- PNG
def write_png(path, width, height, rgb_rows):
    raw = b"".join(b"\0" + row for row in rgb_rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        f.write(chunk(b"IEND", b""))


# ---------------------------------------------------------------- RFB
class RFBError(Exception):
    pass


class Client:
    def __init__(self, host, port, password=None, timeout=30.0):
        t0 = time.monotonic()
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b""
        ver = self.recv(12)
        if not ver.startswith(b"RFB "):
            raise RFBError("not an RFB server: %r" % ver)
        major, minor = int(ver[4:7]), int(ver[8:11])
        self.server_version = "%d.%d" % (major, minor)
        if (major, minor) >= (3, 8):
            minor = 8
        elif (major, minor) >= (3, 7):
            minor = 7
        else:
            minor = 3
        self.sock.sendall(b"RFB 003.%03d\n" % minor)
        if minor == 3:
            sectype = struct.unpack(">I", self.recv(4))[0]
            if sectype == 0:
                raise RFBError("server refused: " + self.reason())
            types = [sectype]
        else:
            n = self.recv(1)[0]
            if n == 0:
                raise RFBError("server refused: " + self.reason())
            types = list(self.recv(n))
        self.security_types = types
        if 1 in types and not password:
            chosen = 1
        elif 2 in types:
            chosen = 2
            if not password:
                raise RFBError("server requires VNC authentication; pass --password")
        elif 1 in types:
            chosen = 1
        else:
            raise RFBError("no supported security type in %r" % types)
        if minor != 3:
            self.sock.sendall(bytes([chosen]))
        if chosen == 2:
            challenge = self.recv(16)
            self.sock.sendall(vnc_auth_response(password, challenge))
        if chosen == 2 or minor == 8:
            result = struct.unpack(">I", self.recv(4))[0]
            if result != 0:
                raise RFBError("authentication failed" + (": " + self.reason() if minor == 8 else ""))
        self.security = {1: "None", 2: "VncAuth"}[chosen]
        self.sock.sendall(b"\x01")  # shared
        w, h = struct.unpack(">HH", self.recv(4))
        self.recv(16)
        name_len = struct.unpack(">I", self.recv(4))[0]
        self.name = self.recv(name_len).decode("utf-8", "replace")
        self.width, self.height = w, h
        self.fb = bytearray(w * h * 4)
        pf = struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
        self.sock.sendall(b"\x00\x00\x00\x00" + pf)
        encodings = [0, 1, -223]  # Raw, CopyRect, DesktopSize
        self.sock.sendall(struct.pack(">BxH", 2, len(encodings)) + b"".join(struct.pack(">i", e) for e in encodings))
        self.handshake_s = time.monotonic() - t0
        self.cut_text = []

    def reason(self):
        n = struct.unpack(">I", self.recv(4))[0]
        return self.recv(n).decode("utf-8", "replace")

    def recv(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(max(65536, n - len(self.buf)))
            if not chunk:
                raise RFBError("connection closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def request(self, incremental=True, region=None):
        x, y, w, h = region or (0, 0, self.width, self.height)
        self.sock.sendall(struct.pack(">BBHHHH", 3, 1 if incremental else 0, x, y, w, h))

    def key(self, keysym, down):
        self.sock.sendall(struct.pack(">BBxxI", 4, 1 if down else 0, keysym))

    def pointer(self, x, y, mask=0):
        self.sock.sendall(struct.pack(">BBHH", 5, mask, x, y))

    def client_cut_text(self, text):
        data = text.encode("latin-1", "replace")
        self.sock.sendall(struct.pack(">BxxxI", 6, len(data)) + data)

    def read_message(self, timeout):
        """Read one server message. Returns a list of updated rectangles for a
        FramebufferUpdate, [] for other messages, None on timeout."""
        self.sock.settimeout(timeout)
        try:
            if not self.buf:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise RFBError("connection closed")
                self.buf += chunk
        except socket.timeout:
            return None
        finally:
            self.sock.settimeout(60)
        kind = self.recv(1)[0]
        if kind == 0:
            self.recv(1)
            n = struct.unpack(">H", self.recv(2))[0]
            rects = []
            for _ in range(n):
                x, y, w, h, enc = struct.unpack(">HHHHi", self.recv(12))
                if enc == 0:
                    data = self.recv(w * h * 4)
                    stride = self.width * 4
                    for row in range(h):
                        off = (y + row) * stride + x * 4
                        self.fb[off:off + w * 4] = data[row * w * 4:(row + 1) * w * 4]
                elif enc == 1:
                    sx, sy = struct.unpack(">HH", self.recv(4))
                    stride = self.width * 4
                    rows = [bytes(self.fb[(sy + r) * stride + sx * 4:(sy + r) * stride + (sx + w) * 4]) for r in range(h)]
                    for r in range(h):
                        off = (y + r) * stride + x * 4
                        self.fb[off:off + w * 4] = rows[r]
                elif enc == -223:
                    self.width, self.height = w, h
                    self.fb = bytearray(w * h * 4)
                else:
                    raise RFBError("unexpected encoding %d" % enc)
                rects.append((x, y, w, h))
            return rects
        if kind == 1:
            self.recv(1)
            _, n = struct.unpack(">HH", self.recv(4))
            self.recv(6 * n)
            return []
        if kind == 2:
            return []
        if kind == 3:
            self.recv(3)
            n = struct.unpack(">I", self.recv(4))[0]
            self.cut_text.append(self.recv(n).decode("latin-1"))
            return []
        raise RFBError("unexpected server message type %d" % kind)

    def rgb_rows(self):
        rows = []
        stride = self.width * 4
        for y in range(self.height):
            line = self.fb[y * stride:(y + 1) * stride]
            # Little-endian 32-bit pixels with red at bit 16: bytes are B, G, R, X.
            row = bytearray(self.width * 3)
            row[0::3] = line[2::4]
            row[1::3] = line[1::4]
            row[2::3] = line[0::4]
            rows.append(bytes(row))
        return rows


def analyse(client):
    w, h = client.width, client.height
    fb = client.fb
    counts = {}
    step = 1 if w * h <= 1500000 else 2
    for y in range(0, h, step):
        base = y * w * 4
        for x in range(0, w, step):
            px = bytes(fb[base + x * 4:base + x * 4 + 3])
            counts[px] = counts.get(px, 0) + 1
    total = sum(counts.values())
    background, bg_count = max(counts.items(), key=lambda kv: kv[1])
    # Magenta (#ff00ff) in B, G, R order.
    mag = b"\xff\x00\xff"
    xs, ys = [], []
    stride = w * 4
    for y in range(h):
        line = fb[y * stride:(y + 1) * stride]
        i = line.find(mag)
        while i != -1:
            if i % 4 == 0:
                xs.append(i // 4)
                ys.append(y)
                break
            i = line.find(mag, i + 1)
    bbox = None
    if ys:
        # Width from the widest magenta run on the middle row.
        midy = ys[len(ys) // 2]
        line = fb[midy * stride:(midy + 1) * stride]
        first = last = None
        for x in range(w):
            if line[x * 4:x * 4 + 3] == mag:
                first = x if first is None else first
                last = x
        bbox = [first, min(ys), last - first + 1, max(ys) - min(ys) + 1]
    return {
        "width": w, "height": h, "name": client.name,
        "distinct_colours": len(counts),
        "background_rgb": "#%02x%02x%02x" % (background[2], background[1], background[0]),
        "non_background_share": round(1 - bg_count / total, 4),
        "magenta_bbox": bbox,
    }


def opt(args, name, default=None, conv=str):
    if name in args:
        return conv(args[args.index(name) + 1])
    return default


def cmd_capture(args):
    host, port, out = args[0], int(args[1]), args[2]
    password = opt(args, "--password")
    timeout = opt(args, "--timeout", 60.0, float)
    t0 = time.monotonic()
    c = Client(host, port, password)
    c.request(incremental=False)
    first = None
    info = None
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rects = c.read_message(1.0)
        if rects is None:
            c.request(incremental=False)
            continue
        if rects:
            first = first or time.monotonic() - t0
            info = analyse(c)
            if info["distinct_colours"] >= 3 and info["non_background_share"] > 0.002:
                break
            c.request(incremental=True)
    if info is None:
        info = analyse(c)
    write_png(out, c.width, c.height, c.rgb_rows())
    info.update({
        "server_version": c.server_version, "security": c.security,
        "security_types": c.security_types, "handshake_s": round(c.handshake_s, 3),
        "first_frame_s": round(first, 3) if first else None,
        "capture_s": round(time.monotonic() - t0, 3), "png": out,
        "non_blank": info["distinct_colours"] >= 3 and info["non_background_share"] > 0.002,
    })
    return info


def overlaps(r, region):
    x, y, w, h = r
    rx, ry, rw, rh = region
    return x < rx + rw and rx < x + w and y < ry + rh and ry < y + h


def cmd_measure(args):
    host, port = args[0], int(args[1])
    password = opt(args, "--password")
    seconds = opt(args, "--seconds", 20.0, float)
    keys = opt(args, "--keys", 10, int)
    region = opt(args, "--region")
    region = tuple(int(v) for v in region.split(",")) if region else None
    c = Client(host, port, password)
    c.request(incremental=False)
    while c.read_message(10.0) == []:
        pass
    # Idle phase: count updates.
    c.request()
    times, sizes = [], []
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        rects = c.read_message(0.5)
        if rects:
            times.append(time.monotonic() - start)
            sizes.append(sum(w * h for _, _, w, h in rects))
            c.request()
    intervals = [round(b - a, 3) for a, b in zip(times, times[1:])]
    result = {
        "idle_seconds": seconds, "updates": len(times),
        "updates_per_s": round(len(times) / seconds, 2),
        "median_interval_s": sorted(intervals)[len(intervals) // 2] if intervals else None,
        "median_update_pixels": sorted(sizes)[len(sizes) // 2] if sizes else None,
    }
    if region and keys:
        cx, cy = region[0] + region[2] // 2, region[1] + region[3] // 2
        c.pointer(cx, cy)
        time.sleep(0.5)
        # Drain updates caused by the pointer move.
        drain_end = time.monotonic() + 1.0
        while time.monotonic() < drain_end:
            if c.read_message(0.2):
                c.request()
        lat = []
        for i in range(keys):
            keysym = ord("a") + (i % 26)
            c.request()
            t0 = time.monotonic()
            c.key(keysym, True)
            c.key(keysym, False)
            got = None
            while time.monotonic() - t0 < 10:
                rects = c.read_message(0.5)
                if rects is None:
                    c.request()
                    continue
                if rects and any(overlaps(r, region) for r in rects):
                    got = time.monotonic() - t0
                    break
                if rects:
                    c.request()
            lat.append(round(got * 1000, 1) if got is not None else None)
            time.sleep(0.3)
        ok = sorted(v for v in lat if v is not None)
        result.update({
            "key_latency_ms": lat,
            "key_latency_median_ms": ok[len(ok) // 2] if ok else None,
            "keys_without_update": sum(1 for v in lat if v is None),
        })
    return result


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "selftest":
        ok = des_encrypt_block(bytes.fromhex("133457799BBCDFF1"), bytes.fromhex("0123456789ABCDEF")).hex() == "85e813540f0ab405"
        print("DES test vector", "ok" if ok else "FAILED")
        return 0 if ok else 1
    try:
        result = {"capture": cmd_capture, "measure": cmd_measure}[cmd](args)
        status = 0
    except (RFBError, OSError) as e:
        result = {"error": "%s: %s" % (type(e).__name__, e)}
        status = 1
    text = json.dumps(result)
    print(text)
    out = opt(args, "--json")
    if out:
        with open(out, "w") as f:
            f.write(text + "\n")
    return status


if __name__ == "__main__":
    sys.exit(main())
