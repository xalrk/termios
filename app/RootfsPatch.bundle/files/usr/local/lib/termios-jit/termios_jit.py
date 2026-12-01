#!/usr/bin/env python3
"""termios-jit: run a supported tool in the JIT lane, or the guest's own copy
when the lane is unavailable.

  termios-jit tsc [TSC ARGS...]        e.g. termios-jit tsc --noEmit -p .
  termios-jit esbuild [ESBUILD ARGS...]
  termios-jit setup [--check]          install the tools' pinned packages

The front end collects the project's files, sends them to the lane through a
transport, prints the tool's output and exits with the tool's status. Files
the tool writes come back and are written inside the project directory only.

Environment:
  TERMIOS_JIT=off              always run the guest tool
  TERMIOS_JIT_TRANSPORT=T      cmd:PROGRAM (run PROGRAM REQUEST RESPONSE), or
                               http://HOST:PORT (a test bridge). Default:
                               cmd:/usr/local/bin/termios jit-exec when that
                               command exists.
  TERMIOS_JIT_FALLBACK=0       exit 69 instead of running the guest tool
  TERMIOS_JIT_STATS=1          print a timing line on stderr
  TERMIOS_JIT_RESULT=FILE      write the lane's response header (JSON) to FILE
  TERMIOS_JIT_TSC_VERSION=any  skip the TypeScript version check
  TERMIOS_JIT_HOME=DIR         where vendor/ (from setup) is; default: this
                               file's directory
  TERMIOS_JIT_COLLECT=python   list and hash files here even when the app's
                               termios jit-exec could do it
  TERMIOS_JIT_HASH_CACHE=off   do not reuse hashes from ~/.cache/termios-jit

Python standard library only; only setup uses the network.
"""
import glob
import hashlib
import json
import os
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

PROTOCOL = 1
EX_UNAVAILABLE = 69
MAX_FILE = 8 << 20
MAX_TOOL_FILE = 32 << 20  # the compiler is 9 MB, esbuild.wasm 14 MB
MAX_SUPPLIED = 512 << 20
MAX_ENTRIES = 200000
MAX_ROUNDS = 4
SKIP_DIRS = {".git", ".hg", ".svn"}
TS_SOURCE = (".ts", ".tsx", ".mts", ".cts")
TS_DECL = (".d.ts", ".d.mts", ".d.cts")


# --- TLP1 container ---

def encode_pack(header, blobs):
    """header: dict; blobs: dict sha256 hex -> bytes."""
    listing, offset = [], 0
    for h, data in blobs.items():
        listing.append({"h": h, "o": offset, "n": len(data)})
        offset += len(data)
    head = dict(header)
    head["blobs"] = listing
    raw = json.dumps(head, separators=(",", ":")).encode()
    return b"".join([b"TLP1", struct.pack("<I", len(raw)), raw] + list(blobs.values()))


def decode_pack(data):
    if data[:4] != b"TLP1":
        raise ValueError("not a TLP1 pack")
    (length,) = struct.unpack("<I", data[4:8])
    header = json.loads(data[8:8 + length])
    region = memoryview(data)[8 + length:]
    blobs = {}
    for b in header.get("blobs", []):
        if b["o"] < 0 or b["n"] < 0 or b["o"] + b["n"] > len(region):
            raise ValueError("blob outside the pack")
        blobs[b["h"]] = bytes(region[b["o"]:b["o"] + b["n"]])
    return header, blobs


# --- Collecting the file set ---

class HashCache:
    """SHA-256 of files by path, reused while size, modification time and
    inode are unchanged, so a warm run reads nothing it already hashed."""

    def __init__(self):
        base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
        self.path = os.path.join(base, "termios-jit", "hashes.json")
        self.enabled = os.environ.get("TERMIOS_JIT_HASH_CACHE") != "off"
        self.data = {}
        self.dirty = False
        if self.enabled:
            try:
                with open(self.path) as f:
                    self.data = json.load(f)
            except (OSError, ValueError):
                self.data = {}

    def get(self, path, st):
        item = self.data.get(path) if self.enabled else None
        if item and item[:3] == [st.st_size, st.st_mtime_ns, st.st_ino]:
            return item[3]
        return None

    def put(self, path, st, h):
        if self.enabled:
            self.data[path] = [st.st_size, st.st_mtime_ns, st.st_ino, h]
            self.dirty = True

    def save(self):
        if not (self.enabled and self.dirty):
            return
        if len(self.data) > 200000:
            self.data = dict(list(self.data.items())[-100000:])
        try:
            os.makedirs(os.path.dirname(self.path), exist_ok=True)
            tmp = self.path + ".%d.tmp" % os.getpid()
            with open(tmp, "w") as f:
                json.dump(self.data, f, separators=(",", ":"))
            os.replace(tmp, self.path)
        except OSError:
            pass


class LazyBlobs:
    """Contents by hash, read from the file only when asked for."""

    def __init__(self, fileset):
        self.fileset = fileset

    def __contains__(self, h):
        return h in self.fileset.paths

    def __getitem__(self, h):
        return self.fileset.content(h)

    def __iter__(self):
        return iter(list(self.fileset.paths))

    def __len__(self):
        return len(self.fileset.paths)

    def keys(self):
        return list(self.fileset.paths)


class FileSet:
    """The manifest of a job: every file, link and directory under the roots,
    with a SHA-256 for the files whose contents the tool is likely to read.
    The app's termios jit-exec builds the same manifest natively (see
    GuestJitCore.c); a test keeps the two identical."""

    def __init__(self, policy, hashes=None):
        self.policy = policy
        self.entries = {}     # path -> entry dict
        self.paths = {}       # sha256 -> path
        self.roots = []
        self.supplied = 0
        self.hashes = hashes
        self.blobs = LazyBlobs(self)

    def supply(self, path, limit=MAX_FILE):
        """Hash a listed regular file so the lane can ask for its contents."""
        entry = self.entries.get(path)
        if entry is None or "h" in entry or "l" in entry or entry.get("d"):
            return False
        try:
            st = os.stat(path)
        except OSError:
            return False
        if st.st_size > limit or self.supplied + st.st_size > MAX_SUPPLIED:
            raise LaneRefused("file set too large")
        h = self.hashes.get(path, st) if self.hashes else None
        if h is None:
            try:
                with open(path, "rb") as f:
                    data = f.read(limit + 1)
            except OSError:
                return False
            if len(data) != st.st_size:
                raise LaneRefused("file changed while being read: " + path)
            h = hashlib.sha256(data).hexdigest()
            if self.hashes:
                self.hashes.put(path, st, h)
        entry["h"] = h
        entry["s"] = st.st_size
        self.paths[h] = path
        self.supplied += st.st_size
        return True

    def content(self, h):
        path = self.paths[h]
        with open(path, "rb") as f:
            data = f.read(MAX_TOOL_FILE + 1)
        if hashlib.sha256(data).hexdigest() != h:
            raise LaneRefused("file changed during the run: " + path)
        return data

    def _add_entry(self, path, st, supply, limit=MAX_FILE):
        if stat.S_ISLNK(st.st_mode):
            self.entries[path] = {"p": path, "l": os.readlink(path)}
        elif stat.S_ISDIR(st.st_mode):
            self.entries[path] = {"p": path, "d": True}
        elif stat.S_ISREG(st.st_mode):
            self.entries[path] = {"p": path, "s": st.st_size, "m": st.st_mode & 0o777}
            if supply:
                self.supply(path, limit)

    def add_path(self, path):
        """List one file, link or directory tree (with the policy's contents)."""
        try:
            st = os.lstat(path)
        except OSError:
            return False
        if stat.S_ISDIR(st.st_mode):
            self.roots.append(path)
            self._walk(path)
        elif stat.S_ISLNK(st.st_mode) or stat.S_ISREG(st.st_mode):
            self._add_entry(path, st, self.policy(path, st.st_size))
        else:
            return False
        if len(self.entries) > MAX_ENTRIES:
            raise LaneRefused("too many files")
        return True

    def _walk(self, top):
        self.entries[top] = {"p": top, "d": True}
        stack = [top]
        while stack:
            directory = stack.pop()
            try:
                names = sorted(os.listdir(directory))
            except OSError:
                continue
            for name in names:
                full = os.path.join(directory, name)
                try:
                    st = os.lstat(full)
                except OSError:
                    continue
                if stat.S_ISDIR(st.st_mode):
                    if name in SKIP_DIRS:
                        continue
                    self.entries[full] = {"p": full, "d": True}
                    stack.append(full)
                elif stat.S_ISLNK(st.st_mode) or stat.S_ISREG(st.st_mode):
                    self._add_entry(full, st, stat.S_ISREG(st.st_mode) and self.policy(full, st.st_size))
            if len(self.entries) > MAX_ENTRIES:
                raise LaneRefused("too many files")

    def add_tool(self, directory, patterns):
        """List and hash the tool's own files: only those the lane needs."""
        if not os.path.isfile(os.path.join(directory, "package.json")):
            return False
        self.roots.append(directory)
        self.entries[directory] = {"p": directory, "d": True}
        for pattern in patterns:
            for path in sorted(glob.glob(os.path.join(glob.escape(directory), pattern))):
                st = os.lstat(path)
                if stat.S_ISREG(st.st_mode):
                    parent = os.path.dirname(path)
                    while parent != directory and parent not in self.entries:
                        self.entries[parent] = {"p": parent, "d": True}
                        parent = os.path.dirname(parent)
                    self._add_entry(path, st, True, MAX_TOOL_FILE)
        return True

    def files(self):
        return [self.entries[p] for p in sorted(self.entries) if p != "/"]


class LaneRefused(Exception):
    pass


def in_node_modules(path):
    return "/node_modules/" in path


def tsc_policy(path, size):
    name = os.path.basename(path)
    if in_node_modules(path):
        return name == "package.json" or name.endswith(TS_DECL)
    if name.endswith(TS_SOURCE):
        return True
    return name.endswith(".json") and size <= (1 << 20)


def esbuild_policy(path, size):
    if in_node_modules(path):
        return os.path.basename(path) == "package.json"
    return size <= MAX_FILE


def find_up(start, name):
    d = start
    while True:
        candidate = os.path.join(d, name)
        if os.path.exists(candidate):
            return candidate
        if d == "/":
            return None
        d = os.path.dirname(d)


def project_root(cwd):
    git = find_up(cwd, ".git")
    return os.path.dirname(git) if git else cwd


def tsc_project_dir(args, cwd):
    for i, a in enumerate(args):
        if a in ("-p", "--project") and i + 1 < len(args):
            target = os.path.join(cwd, args[i + 1])
            return target if os.path.isdir(target) else os.path.dirname(os.path.abspath(target))
        if a in ("-b", "--build"):
            rest = [x for x in args[i + 1:] if not x.startswith("-")]
            if rest:
                target = os.path.join(cwd, rest[0])
                return target if os.path.isdir(target) else os.path.dirname(os.path.abspath(target))
    return cwd


# The tools, their collection policy and the files of their packages the lane
# needs (relative to the package directory under TERMIOS_JIT_HOME/vendor).
TOOLS = {
    "tsc": {"policy": tsc_policy, "bin": "tsc", "package": "typescript",
            "files": ["package.json", "lib/typescript.js", "lib/lib.d.ts", "lib/lib.*.d.ts"]},
    "esbuild": {"policy": esbuild_policy, "bin": "esbuild", "package": "esbuild-wasm",
                "files": ["package.json", "esbuild.wasm", "wasm_exec.js"]},
}


def jit_home():
    return os.environ.get("TERMIOS_JIT_HOME") or os.path.dirname(os.path.abspath(__file__))


def tool_dir(tool):
    return os.path.join(jit_home(), "vendor", TOOLS[tool]["package"])


def job_options(tool, args, cwd):
    options = {"tool_dir": tool_dir(tool)}
    if tool == "tsc":
        project = tsc_project_dir(args, cwd)
        installed = find_up(project, "node_modules/typescript/package.json")
        if installed:
            # Node runs tsc.js from its real path; tsc prints library paths from there.
            options["lib_dir"] = os.path.realpath(os.path.join(os.path.dirname(installed), "lib"))
            if os.environ.get("TERMIOS_JIT_TSC_VERSION") != "any":
                with open(installed) as f:
                    version = json.load(f).get("version", "")
                options["require_version"] = ".".join(version.split(".")[:2])
    return options


def build_job(tool, args, cwd, hashes=None):
    # A process's working directory is a real path; tools print paths from it.
    cwd = os.path.realpath(cwd)
    spec = TOOLS[tool]
    root = project_root(cwd)
    options = job_options(tool, args, cwd)
    fileset = FileSet(spec["policy"], hashes)
    fileset.add_path(root)
    if not fileset.add_tool(options["tool_dir"], spec["files"]):
        raise LaneRefused("the lane's %s files are not installed (run termios-jit setup)" % spec["package"])
    return fileset, root, options


# --- Writing outputs safely ---

def safe_output_path(path, root):
    """Accept only a normalized absolute path inside root whose existing
    parent directories resolve inside root (no symbolic link escape)."""
    if not isinstance(path, str) or "\0" in path or not path.startswith("/"):
        return None
    if os.path.normpath(path) != path or any(c in ("..", ".") for c in path.split("/")):
        return None
    real_root = os.path.realpath(root)
    if not (path + "/").startswith(root.rstrip("/") + "/") or path == root:
        return None
    parent = os.path.dirname(path)
    probe = parent
    while not os.path.exists(probe):
        probe = os.path.dirname(probe)
    if not (os.path.realpath(probe) + "/").startswith(real_root.rstrip("/") + "/") and \
            os.path.realpath(probe) != real_root:
        return None
    if os.path.islink(path):
        return None
    return path


def write_outputs(response, blobs, root):
    written = []
    for out in response.get("outputs") or []:
        path = safe_output_path(out.get("p"), root)
        data = blobs.get(out.get("h"))
        if path is None:
            raise LaneRefused("refusing an output path outside the project: %r" % out.get("p"))
        if data is None or hashlib.sha256(data).hexdigest() != out.get("h"):
            raise LaneRefused("output contents missing or corrupt: " + path)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        # Check again now the directories exist, then write without following links.
        if safe_output_path(path, root) is None:
            raise LaneRefused("refusing an output path outside the project: " + path)
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".termios-jit-")
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
        written.append(path)
    return written


# --- Transports ---

def default_transport():
    configured = os.environ.get("TERMIOS_JIT_TRANSPORT")
    if configured:
        return configured
    if os.path.exists("/usr/local/bin/termios"):
        return "cmd:/usr/local/bin/termios jit-exec"
    return None


def exchange(transport, request_bytes, timeout):
    """Returns the response bytes, or None when the lane is unavailable.
    A callable transport (used by the tests) is called with the request."""
    if callable(transport):
        return transport(request_bytes)
    if transport.startswith("http://"):
        req = urllib.request.Request(transport.rstrip("/") + "/job", data=request_bytes, method="POST",
                                     headers={"Content-Type": "application/octet-stream"})
        try:
            with urllib.request.urlopen(req, timeout=timeout) as response:
                return response.read()
        except OSError:
            return None
    if transport.startswith("cmd:"):
        command = shlex.split(transport[4:])
        with tempfile.TemporaryDirectory(prefix="termios-jit-") as tmp:
            request_path = os.path.join(tmp, "request.tlp")
            response_path = os.path.join(tmp, "response.tlp")
            with open(request_path, "wb") as f:
                f.write(request_bytes)
            try:
                status = subprocess.run(command + [request_path, response_path], timeout=timeout).returncode
            except (OSError, subprocess.TimeoutExpired):
                return None
            if status != 0 or not os.path.exists(response_path):
                return None
            with open(response_path, "rb") as f:
                return f.read()
    raise SystemExit("termios-jit: unknown transport " + transport)


# --- Main flow ---

def native_collect(transport):
    """The app's termios jit-exec lists and hashes the files itself, which is
    much faster than doing it in interpreted Python."""
    mode = os.environ.get("TERMIOS_JIT_COLLECT", "auto")
    if mode in ("native", "python"):
        return mode == "native"
    return isinstance(transport, str) and transport.startswith("cmd:") and "jit-exec" in transport


def run_lane(tool, args, cwd, transport, stats):
    t0 = time.perf_counter()
    cwd = os.path.realpath(cwd)
    env = {k: v for k, v in os.environ.items() if k in ("NODE_ENV", "NO_COLOR", "TZ")}
    if native_collect(transport):
        spec = TOOLS[tool]
        root = project_root(cwd)
        options = job_options(tool, args, cwd)
        options["timeout_ms"] = int(float(os.environ.get("TERMIOS_JIT_TIMEOUT", "600")) * 1000)
        header = {"protocol": PROTOCOL, "kind": "request", "tool": tool, "args": args, "cwd": cwd, "env": env,
                  "options": options, "files": [], "roots": [],
                  "collect": {"policy": tool, "roots": [root], "tool_dir": options["tool_dir"],
                              "tool_files": spec["files"]}}
        request = encode_pack(header, {})
        data = exchange(transport, request, options["timeout_ms"] / 1000 + 120)
        if data is None:
            return None
        response, blobs = decode_pack(data)
        return response, blobs, root, {"collect_ms": 0, "rounds": (response.get("timing") or {}).get("rounds", 1),
                                       "request_bytes": len(request), "files": 0, "collect": "native"}
    hashes = HashCache()
    fileset, root, options = build_job(tool, args, cwd, hashes)
    hashes.save()
    t_collect = time.perf_counter()
    options.setdefault("timeout_ms", int(float(os.environ.get("TERMIOS_JIT_TIMEOUT", "600")) * 1000))
    # The first request carries only the manifest (paths, sizes, hashes) unless
    # TERMIOS_JIT_SEND=all; the lane answers "need" with the hashes it does
    # not hold in its cache, and only those contents are sent.
    send = set(fileset.blobs) if os.environ.get("TERMIOS_JIT_SEND") == "all" else set()
    response = blobs = None
    rounds = exchanges = sent = 0
    while rounds < MAX_ROUNDS and exchanges < 3 * MAX_ROUNDS:
        exchanges += 1
        header = {"protocol": PROTOCOL, "kind": "request", "tool": tool, "args": args, "cwd": cwd,
                  "env": env, "options": options, "files": fileset.files(), "roots": fileset.roots}
        request = encode_pack(header, {h: fileset.blobs[h] for h in send if h in fileset.blobs})
        sent += len(request)
        data = exchange(transport, request, options["timeout_ms"] / 1000 + 60)
        if data is None:
            return None
        response, blobs = decode_pack(data)
        status = response.get("status")
        if status == "need":
            missing = set(response.get("missing") or [])
            if not missing or not missing <= set(fileset.blobs) or missing <= send:
                return {"status": "error", "error": {"code": "need-loop"}}, {}, root, {}
            send = missing
            continue
        if status != "ok":
            return response, blobs, root, {}
        rounds += 1
        # Anything the tool read that was not supplied: supply it and run again.
        before = set(fileset.blobs)
        added = 0
        for path in response.get("misses") or []:
            if path in fileset.entries and fileset.supply(path):
                added += 1
        for path in response.get("outside") or []:
            if path in fileset.entries or not os.path.lexists(path) or path.startswith(("/proc", "/sys", "/dev")):
                continue
            if fileset.add_path(path):
                if os.path.isfile(path) and not os.path.islink(path):
                    fileset.supply(path)
                added += 1
        hashes.save()
        if not added:
            break
        send = set(fileset.blobs) - before
    t_done = time.perf_counter()
    timing = {"collect_ms": (t_collect - t0) * 1000, "lane_ms": (t_done - t_collect) * 1000,
              "rounds": rounds, "request_bytes": sent, "files": len(fileset.entries),
              "supplied_bytes": fileset.supplied, "collect": "python"}
    return response, blobs, root, timing


def fallback(tool, args, cwd, reason):
    if os.environ.get("TERMIOS_JIT_FALLBACK") == "0":
        print("termios-jit: lane unavailable (%s)" % reason, file=sys.stderr)
        return EX_UNAVAILABLE
    local = find_up(cwd, "node_modules/.bin/" + TOOLS[tool]["bin"])
    program = local or shutil.which(TOOLS[tool]["bin"])
    if not program:
        print("termios-jit: lane unavailable (%s) and no local %s" % (reason, tool), file=sys.stderr)
        return 127
    if os.environ.get("TERMIOS_JIT_STATS") == "1":
        print("termios-jit: running %s locally (%s)" % (program, reason), file=sys.stderr)
    sys.stdout.flush()
    os.execv(program, [program] + args)


def main(argv):
    if len(argv) < 2 or argv[1] in ("-h", "--help"):
        print(__doc__.strip())
        return 0 if len(argv) >= 2 else 2
    tool, args = argv[1], argv[2:]
    if tool == "setup":
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "setup.sh")
        os.execv("/bin/sh", ["/bin/sh", script] + args)
    if tool not in TOOLS:
        print("termios-jit: unsupported tool %r (supported: %s)" % (tool, ", ".join(sorted(TOOLS))), file=sys.stderr)
        return 2
    cwd = os.getcwd()
    if os.environ.get("TERMIOS_JIT") == "off":
        return fallback(tool, args, cwd, "TERMIOS_JIT=off")
    transport = default_transport()
    if not transport:
        return fallback(tool, args, cwd, "no transport")
    stats = os.environ.get("TERMIOS_JIT_STATS") == "1"
    try:
        outcome = run_lane(tool, args, cwd, transport, stats)
    except LaneRefused as e:
        return fallback(tool, args, cwd, str(e))
    if outcome is None:
        return fallback(tool, args, cwd, "transport failed")
    response, blobs, root, timing = outcome
    if os.environ.get("TERMIOS_JIT_RESULT"):
        with open(os.environ["TERMIOS_JIT_RESULT"], "w") as f:
            json.dump(dict(response, front_end=timing), f, indent=1)
    if response.get("status") == "cancelled":
        print("termios-jit: cancelled", file=sys.stderr)
        return 130
    if response.get("status") != "ok":
        error = response.get("error") or {}
        return fallback(tool, args, cwd, "%s %s" % (response.get("status"), error.get("code", "")))
    try:
        write_outputs(response, blobs, root)
    except LaneRefused as e:
        print("termios-jit: %s" % e, file=sys.stderr)
        return 1
    sys.stdout.write(response.get("stdout") or "")
    sys.stdout.flush()
    sys.stderr.write(response.get("stderr") or "")
    if stats:
        lane = response.get("timing") or {}
        print("termios-jit: %s in lane: run %.0f ms, lane total %.0f ms, front end collect %.0f ms, "
              "%d files, %d bytes sent, %d round(s)" % (
                  tool, lane.get("run_ms", 0), lane.get("total_ms", 0), timing.get("collect_ms", 0),
                  timing.get("files", 0), timing.get("request_bytes", 0), timing.get("rounds", 0)),
              file=sys.stderr)
    code = response.get("exit_code")
    return code if isinstance(code, int) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
