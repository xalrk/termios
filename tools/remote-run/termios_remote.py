"""termios remote: run heavy commands on a faster machine over ssh.

The project tree is mirrored to the build host with rsync, the command runs
there in the mirrored working directory, and declared outputs come back.
When the host does not answer, the command runs locally. Requires Python 3.11
or newer, ssh and rsync; nothing else on this side and only sh, awk, ps and
rsync on the build host.
"""

import fcntl
import hashlib
import json
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import time

try:
    import tomllib
except ImportError:  # Python < 3.11
    tomllib = None

VERSION = "0.1.0"
PROG = "termios remote"
POLICY_FILE = ".termios-remote.toml"
IGNORE_FILE = ".termios-remote-ignore"
PARTIAL_DIR = ".termios-remote-partial"
GEN_FILE = ".termios-remote-gen"
SHIM_MARKER = "# termios-remote shim"
EXIT_TOOL = 125
EXIT_CONN = 255
STALE_TREE = 254
NO_HELPER = 199

DEFAULT_ENV = [
    "AR", "CC", "CFLAGS", "CGO_ENABLED", "CI", "CMAKE_BUILD_TYPE",
    "CMAKE_GENERATOR", "CPP", "CPPFLAGS", "CXX", "CXXFLAGS", "CARGO_TERM_COLOR",
    "FORCE_COLOR", "GOFLAGS", "LD", "LDFLAGS", "LDLIBS", "MAKEFLAGS", "NO_COLOR",
    "NODE_ENV", "PYTEST_ADDOPTS", "PYTHONDONTWRITEBYTECODE", "PYTHONUNBUFFERED",
    "RANLIB", "RUST_BACKTRACE", "RUST_LOG", "RUSTFLAGS", "TZ",
]
SECRET_RE = re.compile(
    r"(TOKEN|SECRET|PASSW|CREDENTIAL|PRIVATE|SESSION|COOKIE|AUTH|API_?KEY|_KEY$|^KEY_|"
    r"^AWS_|^SSH_|^GH_|^GITHUB_|^GPG_|^NPM_|^DOCKER_)",
    re.I,
)
ENV_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
SAFE_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
SAFE_PATH_RE = re.compile(r"^[A-Za-z0-9._/-]+$")
DEST_RE = re.compile(r"^[A-Za-z0-9_.%@:\[\]-]+$")
INSECURE_SSH_OPTS = re.compile(
    r"^(StrictHostKeyChecking\s*=?\s*(no|off)|UserKnownHostsFile\s*=?\s*/dev/null|"
    r"ProxyCommand|LocalCommand|PermitLocalCommand)",
    re.I,
)

QUIET = False
TIMINGS = []


def token_hex(n):
    return os.urandom(n).hex()


class ToolError(Exception):
    pass


class SyncError(ToolError):
    def __init__(self, msg, status):
        super().__init__(msg)
        self.status = status


def say(msg):
    if not QUIET:
        sys.stderr.write(f"{PROG}: {msg}\n")
        sys.stderr.flush()


def warn(msg):
    sys.stderr.write(f"{PROG}: warning: {msg}\n")
    sys.stderr.flush()


def mark(label, start):
    TIMINGS.append((label, time.monotonic() - start))


def shq(value):
    """Quote bytes or str for POSIX sh."""
    if isinstance(value, str):
        value = os.fsencode(value)
    return b"'" + value.replace(b"'", b"'\\''") + b"'"


def human(n):
    for unit in ("B", "KiB", "MiB", "GiB"):
        if n < 1024 or unit == "GiB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024
    return str(n)


# ---------------------------------------------------------------- paths

def home():
    return os.path.expanduser("~")


def config_dir():
    d = os.environ.get("TERMIOS_REMOTE_CONFIG")
    if d:
        return d
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(home(), ".config")
    return os.path.join(base, "termios-remote")


def state_dir():
    d = os.environ.get("TERMIOS_REMOTE_STATE")
    if d:
        return d
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(home(), ".local", "state")
    return os.path.join(base, "termios-remote")


def default_shim_dir():
    d = os.environ.get("TERMIOS_REMOTE_SHIMS")
    if d:
        return d
    base = os.environ.get("XDG_DATA_HOME") or os.path.join(home(), ".local", "share")
    return os.path.join(base, "termios-remote", "shims")


def private_dir(path):
    os.makedirs(path, mode=0o700, exist_ok=True)
    return path


def control_dir():
    d = os.path.join(state_dir(), "cm")
    # Unix socket paths are limited to about 104 bytes; %C expands to 40.
    if len(d) + 42 > 100:
        d = os.path.join("/tmp", f"termios-remote-{os.getuid()}")
    private_dir(d)
    st = os.lstat(d)
    if st.st_uid != os.getuid() or stat.S_IMODE(st.st_mode) & 0o077:
        raise ToolError(f"control socket directory {d} must be private and owned by this user")
    return d


def helper_source():
    here = os.path.dirname(os.path.realpath(__file__))
    for cand in (os.path.join(here, "remote-helper.sh"),
                 os.path.join(here, "..", "lib", "termios-remote", "remote-helper.sh")):
        if os.path.isfile(cand):
            with open(cand, "rb") as f:
                return f.read()
    raise ToolError("remote-helper.sh not found next to the termios remote script")


def helper_id(data):
    return hashlib.sha256(data).hexdigest()[:12]


def client_id():
    path = os.path.join(private_dir(state_dir()), "client-id")
    try:
        with open(path) as f:
            cid = f.read().strip()
            if re.fullmatch(r"[0-9a-f]{16}", cid):
                return cid
    except FileNotFoundError:
        pass
    cid = token_hex(8)
    write_atomic(path, cid + "\n")
    return cid


def write_atomic(path, text):
    tmp = f"{path}.tmp{os.getpid()}"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def load_json(path, default):
    try:
        with open(path) as f:
            return json.load(f)
    except (FileNotFoundError, ValueError):
        return default


# ---------------------------------------------------------------- config

def toml_value(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, str):
        return json.dumps(v, ensure_ascii=False)
    if isinstance(v, list):
        return "[" + ", ".join(toml_value(x) for x in v) + "]"
    raise TypeError(type(v))


def load_toml(path):
    if tomllib is None:
        raise ToolError("Python 3.11 or newer is required (tomllib)")
    try:
        with open(path, "rb") as f:
            return tomllib.load(f)
    except FileNotFoundError:
        return {}
    except tomllib.TOMLDecodeError as e:
        raise ToolError(f"{path}: {e}")


def hosts_path():
    return os.path.join(config_dir(), "hosts.toml")


def load_hosts():
    data = load_toml(hosts_path())
    hosts = data.get("hosts", {})
    if not isinstance(hosts, dict):
        raise ToolError(f"{hosts_path()}: [hosts] must be a table")
    return data.get("default"), hosts


def save_hosts(default, hosts):
    lines = ["# termios remote build hosts; written by `termios remote setup`.", ""]
    if default:
        lines.append(f"default = {toml_value(default)}")
        lines.append("")
    for name in sorted(hosts):
        lines.append(f"[hosts.{toml_value(name)}]")
        for key in sorted(hosts[name]):
            val = hosts[name][key]
            if val is None:
                continue
            lines.append(f"{key} = {toml_value(val)}")
        lines.append("")
    private_dir(config_dir())
    write_atomic(hosts_path(), "\n".join(lines))


def str_list(value, where):
    if value is None:
        return []
    if isinstance(value, str):
        return [value]
    if not isinstance(value, list) or not all(isinstance(x, str) for x in value):
        raise ToolError(f"{where} must be a list of strings")
    return value


class Policy:
    def __init__(self, root, data):
        self.root = root
        self.host = data.get("host")
        self.remote = str_list(data.get("remote"), "remote")
        self.local = str_list(data.get("local"), "local")
        sync = data.get("sync", {})
        self.exclude = str_list(sync.get("exclude"), "sync.exclude")
        self.include = str_list(sync.get("include"), "sync.include")
        self.gitignore = bool(sync.get("gitignore", True))
        self.sync_git = bool(sync.get("git", False))
        self.back = str_list(sync.get("back"), "sync.back")
        self.back_max = int(sync.get("back_max_bytes", 64 * 1024 * 1024))
        env = data.get("env", {})
        self.env_forward = str_list(env.get("forward"), "env.forward")
        self.env_never = str_list(env.get("never"), "env.never")
        paths = data.get("paths", {})
        if not isinstance(paths, dict):
            raise ToolError("[paths] must map local prefixes to remote prefixes")
        self.path_map = []
        for k, v in paths.items():
            if not (k.startswith("/") and isinstance(v, str) and v.startswith("/")):
                raise ToolError("[paths] entries must be absolute paths")
            self.path_map.append((k.rstrip("/"), v.rstrip("/")))
        self.container = data.get("container", {}) or {}
        jobs = data.get("jobs", {})
        self.notify = str_list(jobs.get("notify"), "jobs.notify")
        for pat in self.exclude + self.include + self.back:
            if "\n" in pat or not pat.strip():
                raise ToolError(f"invalid pattern {pat!r}")


def find_root(start):
    git_root = None
    d = start
    while True:
        if os.path.isfile(os.path.join(d, POLICY_FILE)):
            return d
        if git_root is None and os.path.exists(os.path.join(d, ".git")):
            git_root = d
        parent = os.path.dirname(d)
        if parent == d:
            return git_root
        d = parent


def load_project(cwd=None):
    cwd = cwd or os.getcwd()
    root = find_root(cwd)
    if root is None:
        return None
    if root in ("/", home()):
        raise ToolError(f"refusing to use {root} as a project root; add {POLICY_FILE} to the project")
    data = load_toml(os.path.join(root, POLICY_FILE))
    return Policy(root, data)


def project_id(root):
    name = re.sub(r"[^A-Za-z0-9._-]", "_", os.path.basename(root))[:32].lstrip(".") or "project"
    digest = hashlib.sha256(f"{client_id()}\0{root}".encode("utf-8", "surrogateescape")).hexdigest()[:12]
    return f"{name}-{digest}"


# ---------------------------------------------------------------- host

class Host:
    def __init__(self, name, entry):
        self.name = name
        self.e = entry
        self.dest = entry.get("ssh", name)
        if not DEST_RE.match(self.dest) or self.dest.startswith("-"):
            raise ToolError(f"host {name}: unsupported ssh destination {self.dest!r}")
        self.base = entry.get("base", ".termios-remote")
        if (not SAFE_PATH_RE.match(self.base) or self.base.startswith("-")
                or ".." in self.base.split("/")):
            raise ToolError(f"host {name}: base directory must use only [A-Za-z0-9._/-]")
        self.base = self.base.rstrip("/") or "/"
        for opt in entry.get("ssh_options", []):
            if INSECURE_SSH_OPTS.match(opt):
                raise ToolError(f"host {name}: ssh option {opt!r} is not allowed")
        self.helper_data = helper_source()
        self.helper_path = f"{self.base}/lib/helper-{helper_id(self.helper_data)}.sh"

    def ssh_base(self, master=False):
        cmd = ["ssh"]
        cfg = self.e.get("ssh_config")
        if cfg:
            cmd += ["-F", cfg]
        cmd += [
            "-o", f"ControlPath={control_dir()}/%C",
            "-o", "BatchMode=yes",
            "-o", f"ConnectTimeout={int(self.e.get('connect_timeout', 4))}",
            "-o", "ServerAliveInterval=10",
            "-o", "ServerAliveCountMax=3",
        ]
        cmd += ["-o", "ControlMaster=yes" if master else "ControlMaster=no"]
        if master:
            cmd += ["-o", f"ControlPersist={int(self.e.get('persist', 600))}"]
        if self.e.get("port"):
            cmd += ["-p", str(int(self.e["port"]))]
        if self.e.get("user"):
            cmd += ["-l", self.e["user"]]
        if self.e.get("identity"):
            cmd += ["-i", os.path.expanduser(self.e["identity"])]
        for opt in self.e.get("ssh_options", []):
            cmd += ["-o", opt]
        return cmd

    def rsync_rsh(self):
        parts = []
        for p in self.ssh_base():
            if re.fullmatch(r"[A-Za-z0-9_./=%:@,+-]+", p):
                parts.append(p)
            elif '"' not in p:
                parts.append(f'"{p}"')
            else:
                raise ToolError(f"cannot pass {p!r} to rsync")
        return " ".join(parts)

    def remote(self, *words, tty=False):
        """ssh command line that runs the helper with WORDS.

        Every word uses only [A-Za-z0-9._/-]; the same line works in sh,
        bash, zsh, fish and csh login shells. A missing helper exits 199."""
        for w in words:
            if not re.fullmatch(r"[A-Za-z0-9._/-]+", w):
                raise ToolError(f"internal error: unsafe remote word {w!r}")
        cmd = self.ssh_base() + ["-e", "none", "-o", "LogLevel=ERROR"]
        cmd += ["-tt"] if tty else ["-T"]
        line = " ".join(["/bin/sh", self.helper_path, *words])
        cmd += [self.dest, f"test -r {self.helper_path} && exec {line} || exit {NO_HELPER}"]
        return cmd

    def rsync_path(self, mkdir=None):
        rp = self.e.get("rsync_path", "rsync")
        if not SAFE_PATH_RE.match(rp):
            raise ToolError("rsync_path must use only [A-Za-z0-9._/-]")
        if mkdir:
            return f"mkdir -p {mkdir} && {rp}"
        return rp

    def tree(self, pid):
        return f"{self.base}/p/{pid}/tree"

    def tree_abs(self, pid):
        if self.base.startswith("/"):
            return self.tree(pid)
        h = self.e.get("home")
        if not h:
            return None
        return f"{h}/{self.tree(pid)}"

    def platform(self):
        return (self.e.get("os"), self.e.get("arch"), self.e.get("libc"))

    def describe(self):
        os_, arch, libc = self.platform()
        if os_:
            return f"{self.name} ({arch} {os_}{'' if libc in (None, 'darwin', 'unknown') else ' ' + libc})"
        return self.name


def resolve_host(name, policy):
    default, hosts = load_hosts()
    name = name or os.environ.get("TERMIOS_REMOTE_HOST") or (policy.host if policy else None) or default
    if not name:
        return None
    if name not in hosts:
        raise ToolError(f"unknown host {name!r}; run `{PROG} setup {name}` first")
    return Host(name, hosts[name])


class Connection:
    """Reachability with a shared ssh ControlMaster and a short cache."""

    def __init__(self, host):
        self.host = host
        self.path = os.path.join(private_dir(os.path.join(state_dir(), "hosts")), f"{host.name}.json")
        self.cache = load_json(self.path, {})

    def save(self):
        write_atomic(self.path, json.dumps(self.cache))

    def socket_alive(self):
        # Ask ssh for the socket path, then connect to it directly: this
        # avoids starting a second ssh process on every invocation.
        sock = self.cache.get("socket")
        if not sock or not os.path.exists(sock):
            return False
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(1)
        try:
            s.connect(sock)
            return True
        except OSError:
            return False
        finally:
            s.close()

    def resolve_socket(self):
        try:
            out = subprocess.run(self.host.ssh_base() + ["-G", self.host.dest], capture_output=True,
                                 text=True, timeout=10).stdout
        except (OSError, subprocess.TimeoutExpired):
            return None
        for line in out.splitlines():
            if line.lower().startswith("controlpath "):
                return line.split(" ", 1)[1]
        return None

    def check(self, *, fresh=False):
        now = time.time()
        if not fresh and self.cache.get("down_until", 0) > now:
            return False
        alive = self.socket_alive()
        sock = self.cache.get("socket")
        if not alive and sock and os.path.exists(sock):
            try:
                os.unlink(sock)  # left behind by a master that died
            except OSError:
                pass
        if alive:
            if not fresh and now - self.cache.get("ok_at", 0) < 30:
                return True
            if self.ping():
                self.cache["ok_at"] = now
                self.cache.pop("down_until", None)
                self.save()
                return True
            subprocess.run(self.host.ssh_base() + ["-O", "exit", self.host.dest],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
        return self.start_master()

    def ping(self):
        try:
            r = subprocess.run(self.host.ssh_base() + ["-T", self.host.dest, "true"],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=int(self.host.e.get("connect_timeout", 4)) + 1)
            return r.returncode == 0
        except subprocess.TimeoutExpired:
            return False

    def start_master(self):
        log = os.path.join(state_dir(), "hosts", f"{self.host.name}.ssh.log")
        timeout = int(self.host.e.get("connect_timeout", 4)) + 6
        try:
            with open(log, "w") as lf:
                r = subprocess.run(self.host.ssh_base(master=True) + ["-f", "-N", self.host.dest],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=lf,
                                   timeout=timeout)
            ok = r.returncode == 0
        except subprocess.TimeoutExpired:
            ok = False
        now = time.time()
        if ok:
            self.cache["socket"] = self.resolve_socket()
            self.cache["ok_at"] = now
            self.cache.pop("down_until", None)
            self.cache.pop("error", None)
        else:
            try:
                with open(log) as lf:
                    err = lf.read().strip().splitlines()
            except OSError:
                err = []
            self.cache["error"] = err[-1] if err else "connection timed out"
            self.cache["down_until"] = now + float(self.host.e.get("down_cache", 20))
        self.save()
        return ok

    def last_error(self):
        return self.cache.get("error", "")


# ---------------------------------------------------------------- locking

class ProjectLock:
    """Per-project locks.

    The main lock is exclusive while the mirror is updated and shared while
    commands run and their outputs come back, so a sync never deletes the
    output of a command that is still running or not yet copied back. The
    back lock serialises copy-backs among concurrent runs."""

    def __init__(self, pid):
        d = private_dir(os.path.join(state_dir(), "projects", pid))
        self.fd = os.open(os.path.join(d, "lock"), os.O_RDWR | os.O_CREAT, 0o600)
        self.back_fd = os.open(os.path.join(d, "back.lock"), os.O_RDWR | os.O_CREAT, 0o600)

    def back(self):
        fcntl.flock(self.back_fd, fcntl.LOCK_EX)

    def back_release(self):
        fcntl.flock(self.back_fd, fcntl.LOCK_UN)

    def exclusive(self):
        fcntl.flock(self.fd, fcntl.LOCK_EX)

    def shared(self):
        fcntl.flock(self.fd, fcntl.LOCK_SH)

    def release(self):
        fcntl.flock(self.fd, fcntl.LOCK_UN)


# ---------------------------------------------------------------- tree

def simple_prunes(policy):
    """Directory names and root-anchored paths the local scan may skip.

    Only patterns that rsync also excludes are used, so the scan always
    covers every file rsync could transfer."""
    names = {PARTIAL_DIR}
    anchored = set()
    if not policy.sync_git:
        names.add(".git")
    pats = list(policy.exclude)
    gi = os.path.join(policy.root, ".gitignore")
    if policy.gitignore and os.path.isfile(gi):
        with open(gi, encoding="utf-8", errors="replace") as f:
            lines = [ln.rstrip("\n") for ln in f]
        if not any(ln.startswith("!") for ln in lines):
            pats += [ln for ln in lines if ln and not ln.startswith("#")]
    for pat in pats:
        m = re.fullmatch(r"(/?)([A-Za-z0-9._-]+)/?", pat.strip())
        if not m or m.group(2) in (".", ".."):
            continue
        (anchored if m.group(1) else names).add(m.group(2))
    return names, anchored


def scan_tree(policy):
    names, anchored = simple_prunes(policy)
    root = policy.root
    manifest = {}
    stack = [""]
    while stack:
        rel = stack.pop()
        try:
            it = os.scandir(os.path.join(root, rel) if rel else root)
        except OSError:
            continue
        with it:
            for e in it:
                r = f"{rel}/{e.name}" if rel else e.name
                try:
                    st = e.stat(follow_symlinks=False)
                except OSError:
                    continue
                if stat.S_ISDIR(st.st_mode):
                    if e.name in names or (not rel and e.name in anchored):
                        continue
                    manifest[r] = [-1, 0, st.st_mode]
                    stack.append(r)
                else:
                    manifest[r] = [st.st_size, st.st_mtime_ns, st.st_mode]
    return manifest


def rsync_filters(policy, back_patterns=()):
    rules = []
    for pat in back_patterns:
        rules += back_include_rules(pat)
    for pat in policy.include:
        rules.append(f"+ {pat}")
    rules.append(f"- {PARTIAL_DIR}")
    rules.append(f"- /{GEN_FILE}")
    if not policy.sync_git:
        rules.append("- .git")
    for pat in policy.exclude:
        rules.append(f"- {pat}")
    if policy.gitignore:
        rules.append(":- .gitignore")
    rules.append(f":- {IGNORE_FILE}")
    out = []
    for r in rules:
        out += ["--filter", r]
    return out


def back_include_rules(pat):
    p = pat.strip()
    anchored = p.startswith("/") or "/" in p.rstrip("/")
    p = p.lstrip("/")
    if not anchored:
        return [f"+ {p}", f"+ {p.rstrip('/')}/***"]
    parts = p.rstrip("/").split("/")
    rules = []
    prefix = ""
    for comp in parts[:-1]:
        if any(c in comp for c in "*?["):
            break
        prefix += comp + "/"
        rules.append(f"+ /{prefix}")
    body = p.rstrip("/")
    rules.append(f"+ /{body}")
    if not body.endswith("**"):
        rules.append(f"+ /{body}/***")
    return rules


def glob_regex(pat):
    p = pat.strip()
    anchored = p.startswith("/") or "/" in p.rstrip("/")
    p = p.lstrip("/")
    if p.endswith("/"):
        p += "**"
    out = []
    i = 0
    while i < len(p):
        if p.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif p.startswith("**", i):
            out.append(".*")
            i += 2
        elif p[i] == "*":
            out.append("[^/]*")
            i += 1
        elif p[i] == "?":
            out.append("[^/]")
            i += 1
        elif p[i] == "[":
            j = p.find("]", i + 1)
            if j == -1:
                out.append(re.escape(p[i]))
                i += 1
            else:
                cls = p[i + 1:j].replace("\\", "\\\\")
                if cls.startswith("!"):
                    cls = "^" + cls[1:]
                out.append(f"[{cls}]")
                i = j + 1
        else:
            out.append(re.escape(p[i]))
            i += 1
    body = "".join(out)
    if not anchored:
        body = "(?:.*/)?" + body
    return re.compile(body + "(?:/.*)?")


def matches_any(path, regexes):
    return any(r.fullmatch(path) for r in regexes)


def utc_epoch(text):
    """Seconds since the epoch for rsync's UTC "YYYY/MM/DD-HH:MM:SS"."""
    t = time.strptime(text, "%Y/%m/%d-%H:%M:%S")
    y, m = (t.tm_year, t.tm_mon) if t.tm_mon > 2 else (t.tm_year - 1, t.tm_mon + 12)
    days = 365 * y + y // 4 - y // 100 + y // 400 + (153 * (m - 3) + 2) // 5 + t.tm_mday - 719469
    return days * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec


RSYNC_ESC = re.compile(rb"\\#([0-7]{3})")


def rsync_unescape(raw):
    return os.fsdecode(RSYNC_ESC.sub(lambda m: bytes([int(m.group(1), 8)]), raw))


def safe_rel(path):
    if not path or path.startswith("/") or "\0" in path:
        return False
    return all(c not in ("", ".", "..") for c in path.rstrip("/").split("/"))


# ---------------------------------------------------------------- platform

def local_platform():
    u = os.uname()
    libc = "unknown"
    if u.sysname == "Linux":
        libc = "musl" if any(n.startswith("ld-musl-") for n in _listdir("/lib")) else "glibc"
    elif u.sysname == "Darwin":
        libc = "darwin"
    return u.sysname, u.machine, libc


def _listdir(d):
    try:
        return os.listdir(d)
    except OSError:
        return []


ELF_MACHINES = {3: "i386", 40: "arm", 62: "x86_64", 183: "aarch64", 243: "riscv64"}
MACHO_CPUS = {0x01000007: "x86_64", 0x0100000C: "arm64"}


def executable_platform(path):
    """Return (os, arch, libc) for an ELF or Mach-O file, else None."""
    try:
        with open(path, "rb") as f:
            head = f.read(64)
            if head[:4] == b"\x7fELF" and len(head) >= 64:
                is64 = head[4] == 2
                endian = "little" if head[5] == 1 else "big"
                machine = int.from_bytes(head[18:20], endian)
                arch = ELF_MACHINES.get(machine, f"machine-{machine}")
                if is64:
                    phoff = int.from_bytes(head[32:40], endian)
                    phentsize = int.from_bytes(head[54:56], endian)
                    phnum = int.from_bytes(head[56:58], endian)
                else:
                    phoff = int.from_bytes(head[28:32], endian)
                    phentsize = int.from_bytes(head[42:44], endian)
                    phnum = int.from_bytes(head[44:46], endian)
                libc = "static"
                for i in range(min(phnum, 64)):
                    f.seek(phoff + i * phentsize)
                    ph = f.read(phentsize)
                    if int.from_bytes(ph[0:4], endian) == 3:  # PT_INTERP
                        if is64:
                            off = int.from_bytes(ph[8:16], endian)
                            size = int.from_bytes(ph[32:40], endian)
                        else:
                            off = int.from_bytes(ph[4:8], endian)
                            size = int.from_bytes(ph[16:20], endian)
                        f.seek(off)
                        interp = f.read(min(size, 256))
                        libc = "musl" if b"musl" in interp else "glibc"
                return "Linux", arch, libc
            if head[:4] in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
                cpu = int.from_bytes(head[4:8], "little")
                return "Darwin", MACHO_CPUS.get(cpu, f"cpu-{cpu:x}"), "darwin"
    except OSError:
        pass
    return None


def norm_arch(a):
    return {"arm64": "aarch64", "amd64": "x86_64"}.get(a, a)


def platform_mismatch(exe, here):
    os_, arch, libc = exe
    los, larch, llibc = here
    if os_ != los or norm_arch(arch) != norm_arch(larch):
        return True
    return libc not in ("static", llibc) and os_ == "Linux"


# ---------------------------------------------------------------- run

def remote_env(policy, extra_names):
    names = list(DEFAULT_ENV)
    explicit = set(policy.env_forward if policy else []) | set(extra_names)
    names += sorted(explicit)
    never = set(policy.env_never if policy else [])
    out = {}
    for n in names:
        if n in never or n in out or not ENV_NAME_RE.match(n) or n.lower().startswith("trr_"):
            continue
        if n.startswith("TERMIOS_REMOTE"):
            continue
        if SECRET_RE.search(n) and n not in explicit:
            continue
        v = os.environb.get(os.fsencode(n))
        if v is not None:
            out[n] = v
    return out


def map_args(argv, mappings):
    out = []
    for a in argv:
        b = os.fsencode(a)
        for local, remote in mappings:
            lb, rb = os.fsencode(local), os.fsencode(remote)
            if b == lb or b.startswith(lb + b"/"):
                b = rb + b[len(lb):]
                break
            m = re.match(rb"^(-[^=]*=)(.*)$", b, re.S)
            if m and (m.group(2) == lb or m.group(2).startswith(lb + b"/")):
                b = m.group(1) + rb + m.group(2)[len(lb):]
                break
        out.append(b)
    return out


def build_request(*, pid, rid, cwd, gen, genmode, env, argv, tty, container, ct_root, notify=b"",
                  path_prepend=()):
    lines = [
        b"trr_p=" + shq(pid),
        b"trr_r=" + shq(rid),
        b"trr_cwd=" + shq(cwd),
        b"trr_gen=" + shq(gen),
        b"trr_genmode=" + shq(genmode),
        b"trr_tty=" + (b"1" if tty else b"0"),
        b"trr_notify=" + shq(notify),
        b"TERMIOS_REMOTE=1; export TERMIOS_REMOTE",
    ]
    if container:
        lines += [
            b"trr_ct_rt=" + shq(container["runtime"]),
            b"trr_ct_img=" + shq(container["image"]),
            b"trr_ct_root=" + shq(ct_root),
            b"trr_ct_platform=" + shq(container.get("platform", "")),
            b"trr_ct_user=" + shq(container.get("user", "")),
            b"trr_ct_env=" + shq(" ".join(sorted(env)) + " TERMIOS_REMOTE"),
        ]
    body = [b"trr_env() {"]
    for d in path_prepend:
        body.append(b"PATH=" + shq(d) + b':"$PATH"; export PATH')
    for k, v in sorted(env.items()):
        body.append(k.encode() + b"=" + shq(v) + b"; export " + k.encode())
    body.append(b":")
    body.append(b"}")
    lines += body
    lines.append(b"set -- " + b" ".join(shq(a) for a in argv))
    return b"\n".join(lines) + b"\n"


def container_settings(policy, host, args):
    c = dict(host.e.get("container", {}) or {})
    c.update(policy.container if policy else {})
    if getattr(args, "image", None):
        c["image"] = args.image
    if getattr(args, "no_container", False) or not c.get("image"):
        return None
    rt = c.get("runtime")
    if not rt:
        rt = "podman" if host.e.get("podman") == "yes" and host.e.get("docker") != "yes" else "docker"
    if rt not in ("docker", "podman"):
        raise ToolError("container.runtime must be docker or podman")
    user = c.get("user", "host" if rt == "docker" else "")
    mount = c.get("mount")
    if not mount:
        mount = policy.root
        if user not in ("", "root") and (mount == "/root" or mount.startswith("/root/")):
            # /root is private in most images, and shells resolve `cd` through
            # it, so a non-root container user could not enter the project.
            mount = "/home/termios-remote" + mount[len("/root"):]
    if not mount.startswith("/"):
        raise ToolError("container.mount must be an absolute path")
    return {"runtime": rt, "image": str(c["image"]), "platform": str(c.get("platform", "")), "user": user,
            "mount": mount}


def install_helper(host, force=False):
    """Copy remote-helper.sh to the host unless this version is there."""
    hid = helper_id(host.helper_data)
    record = os.path.join(private_dir(os.path.join(state_dir(), "hosts")), f"{host.name}.helper")
    if not force and load_json(record, {}).get("id") == hid:
        return
    lib = f"{host.base}/lib"
    tmp = f"{host.helper_path}.tmp"
    cmd = host.ssh_base() + ["-T", host.dest, f"mkdir -p {lib} && cat > {tmp} && mv {tmp} {host.helper_path}"]
    r = subprocess.run(cmd, input=host.helper_data, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=60)
    if r.returncode != 0:
        raise ToolError(f"cannot install the helper on {host.name}: {r.stderr.decode(errors='replace').strip()}")
    write_atomic(record, json.dumps({"id": hid}))


class Session:
    """State shared by run, start, sync and pull for one project and host."""

    def __init__(self, policy, host):
        self.policy = policy
        self.host = host
        self.pid = project_id(policy.root)
        self.sdir = private_dir(os.path.join(state_dir(), "projects", self.pid))
        self.spath = os.path.join(self.sdir, f"{host.name}.json")
        self.state = load_json(self.spath, {})
        self.lock = ProjectLock(self.pid)

    def save(self):
        self.state["root"] = self.policy.root
        write_atomic(self.spath, json.dumps(self.state))

    def exclusive(self):
        """Take the project lock and reload state another run may have saved."""
        self.lock.exclusive()
        self.state = load_json(self.spath, {})

    def back_locked(self):
        """Take the copy-back lock (under a shared project lock) and reload state."""
        self.lock.back()
        self.state = load_json(self.spath, {})

    def ensure_helper(self, force=False):
        install_helper(self.host, force)

    def helper_present(self):
        r = subprocess.run(self.host.ssh_base() + ["-T", self.host.dest, "test", "-r", self.host.helper_path],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=20)
        return r.returncode == 0

    def remote_gen(self):
        r = subprocess.run(self.host.remote("gen", self.pid), stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=20)
        return r.stdout.strip() if r.returncode == 0 else None

    def sync_up(self, *, force=False, dry_run=False, manifest=None):
        """Mirror the project to the host. Returns (gen, genmode)."""
        t0 = time.monotonic()
        if manifest is None:
            manifest = scan_tree(self.policy)
        mark("scan", t0)
        if (not force and not dry_run and self.state.get("manifest") == manifest
                and self.state.get("gen") and not self.state.get("dirty")):
            return self.state["gen"], "expect"
        t0 = time.monotonic()
        cmd = ["rsync", "-rlpt", "--delete-after", "--delay-updates", f"--partial-dir={PARTIAL_DIR}",
               f"--timeout={int(self.host.e.get('io_timeout', 120))}",
               "--rsync-path", self.host.rsync_path(mkdir=self.host.tree(self.pid)),
               "-e", self.host.rsync_rsh()]
        if self.host.e.get("compress"):
            cmd.append("-z")
        cmd += os.environ.get("TERMIOS_REMOTE_RSYNC_ARGS", "").split()
        if dry_run:
            cmd += ["-n", "--out-format=%i %n"]
        cmd += rsync_filters(self.policy)
        cmd += ["--", self.policy.root + "/", f"{self.host.dest}:{self.host.tree(self.pid)}/"]
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL)
        mark("sync-up", t0)
        if r.returncode != 0:
            self.state["dirty"] = True
            self.save()
            raise SyncError(f"rsync to {self.host.name} failed with status {r.returncode}", r.returncode)
        if dry_run:
            return None, None
        gen = token_hex(8)
        self.state.update(manifest=manifest, gen=gen, dirty=False, synced_at=time.time())
        self.save()
        return gen, "set"

    def sync_back(self, *, back=(), max_bytes=None, report_only=False, since_ns=None):
        """Copy files the remote changed back to the project.

        A file counts as changed on the remote when it differs from what the
        last sync sent. It is copied when the local copy is still what was
        sent (or, for files the sync does not cover, was not modified since
        since_ns) and it matches the declared outputs, if any."""
        t0 = time.monotonic()
        if since_ns is None:
            since_ns = int(self.state.get("synced_at", 0) * 1e9)
        manifest = self.state.get("manifest") or {}
        declared = list(back) or list(self.policy.back)
        regexes = [glob_regex(p) for p in declared]
        cap = self.policy.back_max if max_bytes is None else max_bytes
        cmd = ["rsync", "-n", "-rlpt", "--delete", "--out-format=%i|%l|%M|%n",
               "--rsync-path", self.host.rsync_path(), "-e", self.host.rsync_rsh()]
        cmd += rsync_filters(self.policy, declared)
        cmd += ["--", f"{self.host.dest}:{self.host.tree(self.pid)}/", self.policy.root + "/"]
        env = dict(os.environ, TZ="UTC", LC_ALL="C")
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, env=env)
        mark("back-check", t0)
        if r.returncode not in (0, 24):
            warn(f"could not compare outputs on {self.host.name} (rsync status {r.returncode})")
            return
        copy, conflicts, undeclared, deleted = [], [], [], []
        for raw in r.stdout.split(b"\n"):
            parts = raw.split(b"|", 3)
            if len(parts) != 4:
                continue
            item, size, mtime, name = parts
            path = rsync_unescape(name).rstrip("/")
            if not safe_rel(path):
                continue
            m = manifest.get(path)
            if item.startswith(b"*deleting"):
                if m and m[0] >= 0 and self._local_unchanged(path, m, since_ns):
                    deleted.append(path)
                continue
            if len(item) < 2 or item[1:2] not in (b"f", b"L") or item[:1] not in (b">", b"c", b"."):
                continue
            try:
                rsize = int(size)
                rtime = utc_epoch(mtime.decode())
            except ValueError:
                continue
            remote_changed = m is None or m[0] != rsize or int(m[1] // 1_000_000_000) != int(rtime)
            if not remote_changed:
                continue
            if not self._local_unchanged(path, m, since_ns):
                conflicts.append(path)
                continue
            if regexes and not matches_any(path, regexes):
                undeclared.append(path)
                continue
            copy.append((path, rsize))
        chosen, over, total = [], [], 0
        for path, size in copy:
            if total + size > cap:
                over.append(path)
                continue
            total += size
            chosen.append(path)
        if report_only:
            for p in chosen:
                say(f"would copy back {p}")
            chosen = []
        if chosen:
            t0 = time.monotonic()
            cmd = ["rsync", "-rlpt", "--safe-links", f"--partial-dir={PARTIAL_DIR}", "--from0",
                   "--files-from=-", f"--timeout={int(self.host.e.get('io_timeout', 120))}",
                   "--rsync-path", self.host.rsync_path(), "-e", self.host.rsync_rsh(),
                   "--", f"{self.host.dest}:{self.host.tree(self.pid)}/", self.policy.root + "/"]
            listing = b"".join(os.fsencode(p) + b"\0" for p in chosen)
            r = subprocess.run(cmd, input=listing)
            mark("back-copy", t0)
            if r.returncode != 0:
                warn(f"copying outputs back failed with rsync status {r.returncode}")
            else:
                say(f"copied back {len(chosen)} file{'s' if len(chosen) != 1 else ''} ({human(total)})")
                self._record_copied(chosen)
                self._check_executables(chosen)
        if conflicts:
            warn("changed on both sides; kept the local version: " + ", ".join(conflicts[:10])
                 + (" ..." if len(conflicts) > 10 else ""))
        if undeclared:
            warn("changed on the remote outside declared outputs (not copied): " + ", ".join(undeclared[:10])
                 + (" ..." if len(undeclared) > 10 else ""))
        if over:
            warn(f"skipped {len(over)} file(s) over the {human(cap)} copy-back limit: " + ", ".join(over[:10]))
        if deleted:
            warn("deleted on the remote, kept locally: " + ", ".join(deleted[:10]))
        if undeclared or over or deleted or conflicts or report_only:
            # The next run must restore the mirror before trusting it.
            self.state["dirty"] = True
            self.save()

    def _local_unchanged(self, path, m, since_ns):
        try:
            st = os.lstat(os.path.join(self.policy.root, path))
        except FileNotFoundError:
            return m is None
        if m is None:
            # Outside the scanned tree (an ignored output directory) or new:
            # unchanged unless written locally after the run began.
            return st.st_mtime_ns < since_ns
        return m[0] == st.st_size and m[1] == st.st_mtime_ns

    def _record_copied(self, paths):
        """Add copied files to the manifest so the next run can skip rsync."""
        manifest = self.state.get("manifest")
        if manifest is None:
            return
        names, anchored = simple_prunes(self.policy)
        for p in paths:
            comps = p.split("/")
            if comps[0] in anchored or any(c in names for c in comps[:-1]):
                continue
            for i in range(1, len(comps)):
                d = "/".join(comps[:i])
                if d not in manifest:
                    try:
                        manifest[d] = [-1, 0, os.lstat(os.path.join(self.policy.root, d)).st_mode]
                    except OSError:
                        pass
            try:
                st = os.lstat(os.path.join(self.policy.root, p))
            except OSError:
                continue
            manifest[p] = [st.st_size, st.st_mtime_ns, st.st_mode]
        self.save()

    def _check_executables(self, paths):
        here = local_platform()
        for p in paths:
            full = os.path.join(self.policy.root, p)
            try:
                if not os.access(full, os.X_OK) or not os.path.isfile(full):
                    continue
            except OSError:
                continue
            exe = executable_platform(full)
            if exe and platform_mismatch(exe, here):
                warn(f"{p} is a {exe[1]} {exe[0]} ({exe[2]}) executable; this machine is "
                     f"{here[1]} {here[0]} ({here[2]}) and may not run it")


def _which(cmd, path=None):
    import shutil  # only needed on the local path and in doctor
    return shutil.which(cmd, path=path)


def run_local(argv, reason=None):
    if reason:
        say(reason)
    env = dict(os.environ, TERMIOS_REMOTE_DEPTH="1")
    shims = {os.path.realpath(default_shim_dir())}
    if os.environ.get("TERMIOS_REMOTE_SHIM_DIR"):
        shims.add(os.path.realpath(os.environ["TERMIOS_REMOTE_SHIM_DIR"]))
    env["PATH"] = os.pathsep.join(p for p in env.get("PATH", "").split(os.pathsep)
                                  if p and os.path.realpath(p) not in shims)
    exe = _which(argv[0], path=env["PATH"])
    if exe is None:
        sys.stderr.write(f"{PROG}: {argv[0]}: command not found\n")
        return 127
    sys.stdout.flush()
    sys.stderr.flush()
    try:
        os.execve(exe, argv, env)
    except OSError as e:
        sys.stderr.write(f"{PROG}: {argv[0]}: {e.strerror}\n")
        return 126


def stdin_is_pipe():
    try:
        mode = os.fstat(0).st_mode
    except OSError:
        return False
    return stat.S_ISFIFO(mode) or stat.S_ISSOCK(mode)


def relay_stdin(proc):
    try:
        while True:
            data = os.read(0, 65536)
            if not data:
                break
            proc.stdin.write(data)
            proc.stdin.flush()
    except OSError:
        pass
    try:
        proc.stdin.close()
    except OSError:
        pass


def exec_remote(sess, request_for, tty):
    """Run the request on the host; returns (status, interrupted_signal)."""
    host = sess.host
    rid = "r" + token_hex(6)
    state = {"count": 0, "last": None}
    first = {signal.SIGINT: "INT", signal.SIGQUIT: "QUIT", signal.SIGTERM: "TERM", signal.SIGHUP: "HUP"}

    def forward(signum, _frame):
        state["count"] += 1
        state["last"] = signum
        name = first.get(signum, "TERM")
        if state["count"] == 2:
            name = "TERM"
        elif state["count"] >= 3:
            name = "KILL"
        try:
            subprocess.run(host.remote("kill", sess.pid, rid, name), stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=8)
        except (OSError, subprocess.TimeoutExpired):
            pass
        if state["count"] >= 4 and proc is not None:
            proc.kill()

    proc = None
    req = request_for(rid)
    cmd = host.remote("run", req.hex(), tty=tty)
    caught = (signal.SIGINT, signal.SIGQUIT, signal.SIGTERM, signal.SIGHUP)
    old = {s: signal.signal(s, signal.SIG_IGN) for s in caught}
    relay = None
    try:
        t0 = time.monotonic()
        try:
            if tty:
                # ssh owns the terminal (raw mode); Ctrl-C travels as a byte.
                proc = subprocess.Popen(cmd, restore_signals=True)
            else:
                # The multiplexing client exits on SIGINT whatever its
                # inherited disposition, which would drop the exit status.
                # Keep it out of the terminal's process group; Ctrl-C reaches
                # the remote command through `kill` instead. A terminal on
                # stdin cannot be read from another session, so relay it.
                stdin_tty = os.isatty(0)
                proc = subprocess.Popen(cmd, restore_signals=True, start_new_session=True,
                                        stdin=subprocess.PIPE if stdin_tty else None)
                if stdin_tty:
                    import threading
                    relay = threading.Thread(target=relay_stdin, args=(proc,), daemon=True)
                    relay.start()
        except OSError as e:
            raise ToolError(f"cannot start ssh: {e}")
        for s in caught:
            if tty and s in (signal.SIGINT, signal.SIGQUIT):
                continue
            signal.signal(s, forward)
        while True:
            try:
                status = proc.wait()
                break
            except InterruptedError:
                continue
        mark("exec", t0)
    finally:
        for s, h in old.items():
            signal.signal(s, h)
    if status < 0:
        status = 128 - status
    return status, state["last"]


def do_run(args, argv):
    policy = load_project()
    if policy is None:
        return run_local(argv, f"not inside a project (no .git or {POLICY_FILE}); running {argv[0]} locally")
    host = resolve_host(args.host, policy)
    if host is None:
        return run_local(argv, f"no build host configured; running {argv[0]} locally")
    cwd = os.getcwd()
    rel = os.path.relpath(cwd, policy.root)
    if rel == ".":
        rel = ""
    if rel.startswith(".."):
        raise ToolError("the working directory is outside the project root")
    conn = Connection(host)
    t0 = time.monotonic()
    up = conn.check()
    mark("connect", t0)
    if not up:
        reason = conn.last_error()
        if args.local_if_unreachable:
            return run_local(argv, f"{host.name} unreachable ({reason}); running {argv[0]} locally")
        raise ToolError(f"{host.name} unreachable: {reason}")
    sess = Session(policy, host)
    container = container_settings(policy, host, args)
    env = remote_env(policy, args.env)
    mappings = [(policy.root, container["mount"] if container else (host.tree_abs(sess.pid) or policy.root))]
    mappings += policy.path_map
    margv = map_args(argv, mappings)
    if not container and host.tree_abs(sess.pid) is None:
        warn("remote home unknown; run setup again to map absolute paths")
    for a in argv:
        if a.startswith("/") and os.path.exists(a) and not (a == policy.root or a.startswith(policy.root + "/")) \
                and not any(a == lp or a.startswith(lp + "/") for lp, _ in policy.path_map):
            warn(f"argument {a} is outside the project and is not available on {host.name}")
    sess.ensure_helper()
    if args.dry_run:
        sess.sync_up(force=True, dry_run=True)
        say(f"would run on {host.describe()} in {rel or '.'}: " + " ".join(shq(a).decode(errors='replace') for a in margv))
        return 0
    run_start = time.time_ns()
    sess.exclusive()
    try:
        if args.sync == "never":
            gen, genmode = "", "none"
        else:
            gen, genmode = sess.sync_up(force=(args.sync == "always"))
            if genmode == "expect" and stdin_is_pipe():
                # A retry after a stale tree would lose piped input; check first.
                if sess.remote_gen() != gen:
                    gen, genmode = sess.sync_up(force=True)
    except SyncError as e:
        sess.lock.release()
        # rsync reports 255 for ssh failures and 12, 30 or 35 for broken or
        # timed-out transfers: the host went away after the check.
        if e.status in (12, 30, 35, 255) and args.local_if_unreachable:
            conn.cache["ok_at"] = 0
            conn.cache["down_until"] = time.time() + float(host.e.get("down_cache", 20))
            conn.cache["error"] = str(e)
            conn.save()
            return run_local(argv, f"{e}; running {argv[0]} locally")
        raise
    sess.lock.release()
    sess.lock.shared()
    say(f"running {argv[0]} on {host.describe()}")

    def request_for(rid):
        return build_request(pid=sess.pid, rid=rid, cwd=rel, gen=gen, genmode=genmode, env=env, argv=margv,
                             tty=args.tty, container=container, ct_root=container["mount"] if container else "",
                             path_prepend=host.e.get("path_prepend", []))

    status, interrupted = exec_remote(sess, request_for, args.tty)
    if status in (NO_HELPER, STALE_TREE) and not interrupted:
        retry = False
        if status == NO_HELPER and not sess.helper_present():
            sess.ensure_helper(force=True)
            retry = True
        elif status == STALE_TREE and sess.remote_gen() != gen:
            sess.lock.release()
            sess.exclusive()
            gen, genmode = sess.sync_up(force=True)
            sess.lock.release()
            sess.lock.shared()
            retry = True
        if retry:
            if stdin_is_pipe():
                warn("retrying with piped input; data already sent was lost")
            status, interrupted = exec_remote(sess, request_for, args.tty)
    if status == EXIT_CONN and not conn.socket_alive():
        sess.lock.release()
        warn(f"lost the connection to {host.name}; the command may not have finished")
        conn.cache["ok_at"] = 0
        conn.save()
        return status
    if args.sync != "never" and not args.no_back:
        # Still holding the shared lock: no sync can replace the mirror
        # before this run's outputs are back.
        sess.back_locked()
        try:
            sess.sync_back(back=args.back, max_bytes=args.back_max, report_only=args.back_report,
                           since_ns=run_start)
        finally:
            sess.lock.back_release()
    sess.lock.release()
    if interrupted and status == 128 + interrupted:
        signal.signal(interrupted, signal.SIG_DFL)
        print_timings(args)
        os.kill(os.getpid(), interrupted)
    print_timings(args)
    return status


def print_timings(args):
    if getattr(args, "timings", False) or os.environ.get("TERMIOS_REMOTE_TIMINGS"):
        total = sum(t for _, t in TIMINGS)
        parts = " ".join(f"{k}={t * 1000:.0f}ms" for k, t in TIMINGS)
        sys.stderr.write(f"{PROG}: timings {parts} total={total * 1000:.0f}ms\n")
        TIMINGS.clear()


# ---------------------------------------------------------------- jobs

def job_context(args):
    policy = load_project()
    if policy is None:
        raise ToolError(f"not inside a project (no .git or {POLICY_FILE})")
    host = resolve_host(args.host, policy)
    if host is None:
        raise ToolError("no build host configured")
    conn = Connection(host)
    if not conn.check():
        raise ToolError(f"{host.name} unreachable: {conn.last_error()}")
    sess = Session(policy, host)
    sess.ensure_helper()
    return sess


def do_start(args, argv):
    sess = job_context(args)
    policy, host = sess.policy, sess.host
    name = args.name or re.sub(r"[^A-Za-z0-9._-]", "_", os.path.basename(argv[0]))[:24].lstrip("._-") \
        + "-" + token_hex(2)
    if not SAFE_NAME_RE.match(name):
        raise ToolError("job names use letters, digits, '.', '_' and '-'")
    rel = os.path.relpath(os.getcwd(), policy.root)
    rel = "" if rel == "." else rel
    container = container_settings(policy, host, args)
    env = remote_env(policy, args.env)
    mappings = [(policy.root, container["mount"] if container else (host.tree_abs(sess.pid) or policy.root))]
    margv = map_args(argv, mappings + policy.path_map)
    notify = b" ".join(shq(a) for a in (args.notify or policy.notify or host.e.get("notify", [])))
    sess.exclusive()
    try:
        gen, _ = sess.sync_up(force=True)
    finally:
        sess.lock.release()
    req = build_request(pid=sess.pid, rid=name, cwd=rel, gen=gen, genmode="set", env=env, argv=margv,
                        tty=False, container=container, ct_root=container["mount"] if container else "", notify=notify,
                        path_prepend=host.e.get("path_prepend", []))
    r = subprocess.run(host.remote("job-start", req.hex(), args.backend), stdin=subprocess.DEVNULL)
    if r.returncode != 0:
        return r.returncode
    say(f"job {name} started on {host.describe()}; `{PROG} attach {name}` or `{PROG} logs -f {name}`")
    return 0


def job_simple(args, sub, *extra, tty=False, capture=False):
    sess = job_context(args)
    if not SAFE_NAME_RE.match(args.job):
        raise ToolError("invalid job name")
    cmd = sess.host.remote(sub, sess.pid, args.job, *extra, tty=tty)
    if capture:
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    return subprocess.run(cmd, stdin=None if tty else subprocess.DEVNULL).returncode


def do_wait(args):
    sess = job_context(args)
    delay = 1.0
    while True:
        r = subprocess.run(sess.host.remote("job-status", sess.pid, args.job), stdin=subprocess.DEVNULL,
                           capture_output=True, text=True)
        st = r.stdout.strip()
        if r.returncode != 0:
            Connection(sess.host).check(fresh=True)
        elif st != "running":
            break
        time.sleep(delay)
        delay = min(delay * 1.5, 10)
    print(f"{args.job}: {st}")
    if args.pull:
        sess.exclusive()
        try:
            sess.sync_back(back=args.back)
        finally:
            sess.lock.release()
    if args.notify_local:
        subprocess.run(args.notify_local, shell=True,
                       env=dict(os.environ, TERMIOS_REMOTE_JOB=args.job, TERMIOS_REMOTE_STATUS=st))
    if st.startswith("exited "):
        return int(st.split()[1])
    return 1


# ---------------------------------------------------------------- setup

KEY_HELP = """\
Key-based login to {dest} is not set up. Run these commands yourself:

  ssh-keygen -t ed25519 -f ~/.ssh/id_ed25519
  ssh-copy-id -i ~/.ssh/id_ed25519.pub {dest}

If ssh-copy-id is missing, append ~/.ssh/id_ed25519.pub to ~/.ssh/authorized_keys
on the build host. Then run `{prog} setup {dest}` again. termios remote never
asks for or stores passwords."""

HOSTKEY_HELP = """\
The host key of {dest} is not known or does not match. Connect once by hand
and compare the fingerprint with the one the build host reports
(`ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub` on that machine):

  ssh {dest} true

Then run `{prog} setup {dest}` again."""


def do_setup(args):
    default, hosts = load_hosts()
    name = args.name or re.sub(r"[^A-Za-z0-9._-]", "_", args.dest.split("@")[-1])
    if not SAFE_NAME_RE.match(name):
        raise ToolError("host names use letters, digits, '.', '_' and '-'")
    entry = dict(hosts.get(name, {}))
    entry["ssh"] = args.dest
    for key in ("port", "user", "identity", "base", "ssh_config"):
        v = getattr(args, key)
        if v is not None:
            entry[key] = v
    if args.ssh_option:
        entry["ssh_options"] = args.ssh_option
    host = Host(name, entry)
    probe_cmd = host.ssh_base() + ["-o", "ControlMaster=no", "-T", host.dest, "true"]
    r = subprocess.run(probe_cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        err = r.stderr.strip()
        if "Permission denied" in err:
            print(KEY_HELP.format(dest=args.dest, prog=PROG), file=sys.stderr)
        elif "Host key verification failed" in err or "REMOTE HOST IDENTIFICATION" in err:
            print(HOSTKEY_HELP.format(dest=args.dest, prog=PROG), file=sys.stderr)
        else:
            print(f"{PROG}: cannot reach {args.dest}: {err or 'no answer'}", file=sys.stderr)
        return 2
    conn = Connection(host)
    if not conn.check(fresh=True):
        raise ToolError(f"cannot open a shared connection: {conn.last_error()}")
    cmd = host.ssh_base() + ["-T", host.dest, f"mkdir -p {host.base}/lib {host.base}/p"]
    subprocess.run(cmd, stdin=subprocess.DEVNULL, check=True)
    install_helper(host, force=True)
    r = subprocess.run(host.remote("probe"), stdin=subprocess.DEVNULL, capture_output=True, text=True,
                       timeout=60)
    info = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
    if info.get("helper") != "ok":
        raise ToolError(f"helper probe failed: {r.stderr.strip()}")
    for k in ("os", "arch", "libc", "home", "tmux", "docker", "podman", "binfmt_aarch64", "rsync"):
        entry[k] = info.get(k, "")
    entry["cores"] = int(info.get("cores") or 1)
    samples = []
    for _ in range(5):
        t0 = time.monotonic()
        subprocess.run(host.ssh_base() + ["-T", host.dest, "true"], stdin=subprocess.DEVNULL)
        samples.append(time.monotonic() - t0)
    samples.sort()
    entry["rtt_ms"] = int(samples[len(samples) // 2] * 1000)
    hosts[name] = entry
    if not default or args.default:
        default = name
    save_hosts(default, hosts)
    if not entry["rsync"]:
        warn("rsync was not found on the build host; install it there")
    elif entry["rsync"].split(".")[0] in ("2",):
        warn(f"the build host has rsync {entry['rsync']}; rsync 3.x is required (set rsync_path)")
    print(f"{name}: {entry['arch']} {entry['os']} {entry['libc']}, {entry['cores']} cores, "
          f"rsync {entry['rsync'] or 'missing'}, command round trip {entry['rtt_ms']} ms"
          f"{' (default host)' if default == name else ''}")
    if entry["os"] != "Linux" or norm_arch(entry["arch"]) != "aarch64" or entry["libc"] != "musl":
        print("Executables built there will not run on this device unless the build targets "
              "aarch64 Linux musl (see container.image in the policy file).")
    return 0


# ---------------------------------------------------------------- wrappers

SHIM_TEMPLATE = """#!/bin/sh
{marker} for {name}
# Runs {name} through termios remote unless TERMIOS_REMOTE_DEPTH or
# TERMIOS_REMOTE_OFF is set, in which case the next {name} on PATH runs.
if [ -z "${{TERMIOS_REMOTE_DEPTH:-}}" ] && [ -z "${{TERMIOS_REMOTE_OFF:-}}" ]; then
    TERMIOS_REMOTE_SHIM_DIR={qdir}
    export TERMIOS_REMOTE_SHIM_DIR
    exec {prog} shim {qname} "$@"
fi
trr_dir={qdir}
trr_ifs=$IFS
IFS=:
for trr_p in $PATH; do
    [ "$trr_p" = "$trr_dir" ] && continue
    if [ -x "$trr_p"/{qname} ] && [ ! -d "$trr_p"/{qname} ]; then
        IFS=$trr_ifs
        exec "$trr_p"/{qname} "$@"
    fi
done
printf '%s: command not found\\n' {qname} >&2
exit 127
"""


def do_wrap(args):
    d = os.path.abspath(args.dir or default_shim_dir())
    os.makedirs(d, exist_ok=True)
    prog = os.path.realpath(sys.argv[0])
    for name in args.names:
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]*", name):
            raise ToolError(f"invalid command name {name!r}")
        path = os.path.join(d, name)
        if os.path.exists(path):
            with open(path, errors="replace") as f:
                if SHIM_MARKER not in f.read(200):
                    raise ToolError(f"{path} exists and is not a termios remote shim")
        text = SHIM_TEMPLATE.format(marker=SHIM_MARKER, name=name, qname=shq(name).decode(),
                                    qdir=shq(d).decode(), prog=shq(prog).decode())
        write_atomic(path, text)
        os.chmod(path, 0o755)
    print(f"wrapped {', '.join(args.names)} in {d}")
    path_dirs = os.environ.get("PATH", "").split(os.pathsep)
    if not path_dirs or os.path.realpath(path_dirs[0]) != os.path.realpath(d):
        print(f'Put the shim directory first on PATH, for example in ~/.profile:\n  export PATH="{d}:$PATH"')
    return 0


def do_unwrap(args):
    d = os.path.abspath(args.dir or default_shim_dir())
    removed = []
    for name in (args.names or _listdir(d)):
        path = os.path.join(d, name)
        try:
            with open(path, errors="replace") as f:
                if SHIM_MARKER not in f.read(200):
                    continue
        except (FileNotFoundError, IsADirectoryError):
            continue
        os.unlink(path)
        removed.append(name)
    print(f"removed {', '.join(removed) if removed else 'no shims'}")
    return 0


def do_shim(args):
    name = args.name
    argv = [name] + args.args
    try:
        policy = load_project()
    except ToolError:
        policy = None
    if policy is None:
        return run_local(argv)
    if name in policy.local or (policy.remote and name not in policy.remote):
        return run_local(argv)
    ns = RunDefaults()
    return do_run(ns, argv)


class RunDefaults:
    host = None
    sync = "auto"
    back = []
    back_max = None
    back_report = False
    no_back = False
    tty = False
    env = []
    dry_run = False
    image = None
    no_container = False
    timings = False

    def __init__(self):
        self.local_if_unreachable = os.environ.get("TERMIOS_REMOTE_LOCAL_FALLBACK", "1") != "0"
        self.tty = os.environ.get("TERMIOS_REMOTE_TTY") == "1"


# ---------------------------------------------------------------- info

def do_hosts(args):
    default, hosts = load_hosts()
    if args.remove:
        if args.remove not in hosts:
            raise ToolError(f"unknown host {args.remove}")
        del hosts[args.remove]
        if default == args.remove:
            default = next(iter(sorted(hosts)), None)
        save_hosts(default, hosts)
        print(f"removed {args.remove}")
        return 0
    if args.default:
        if args.default not in hosts:
            raise ToolError(f"unknown host {args.default}")
        save_hosts(args.default, hosts)
        default = args.default
    if not hosts:
        print(f"no hosts; add one with `{PROG} setup HOST`")
    for name in sorted(hosts):
        e = hosts[name]
        print(f"{'*' if name == default else ' '} {name}\t{e.get('ssh', name)}\t{e.get('arch', '?')} "
              f"{e.get('os', '?')} {e.get('libc', '')}\t{e.get('cores', '?')} cores\t{e.get('rtt_ms', '?')} ms")
    return 0


def do_status(args):
    policy = load_project()
    if policy is None:
        print(f"not inside a project (no .git or {POLICY_FILE})")
        return 1
    print(f"project   {policy.root}")
    print(f"policy    {os.path.join(policy.root, POLICY_FILE) if os.path.isfile(os.path.join(policy.root, POLICY_FILE)) else '(defaults)'}")
    host = resolve_host(args.host, policy)
    if host is None:
        print("host      (none configured)")
        return 1
    sess = Session(policy, host)
    print(f"host      {host.describe()}  ssh {host.dest}")
    print(f"remote    {host.tree(sess.pid)}")
    conn = Connection(host)
    up = conn.check()
    print(f"reachable {'yes' if up else 'no: ' + conn.last_error()}")
    synced = sess.state.get("synced_at")
    print(f"synced    {time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(synced)) if synced else 'never'}"
          f"{' (mirror needs a resync)' if sess.state.get('dirty') else ''}")
    if up:
        sess.ensure_helper()
        r = subprocess.run(host.remote("job-list", sess.pid), stdin=subprocess.DEVNULL, capture_output=True,
                           text=True)
        jobs = [ln.split("\t") for ln in r.stdout.splitlines() if ln.count("\t") == 3]
        for j in jobs:
            print(f"job       {j[0]}  {j[3]}  ({j[1]}, started {time.strftime('%H:%M:%S', time.localtime(int(j[2] or 0)))})")
        if not jobs:
            print("jobs      none")
    return 0


def do_doctor(args):
    problems = 0

    def check(ok, label, detail=""):
        nonlocal problems
        print(f"[{'ok' if ok else '!!'}] {label}{': ' + detail if detail else ''}")
        if not ok:
            problems += 1

    check(sys.version_info >= (3, 11), "python", sys.version.split()[0])
    for tool in ("ssh", "rsync"):
        path = _which(tool)
        ver = ""
        if path:
            r = subprocess.run([tool, "-V" if tool == "ssh" else "--version"], capture_output=True, text=True)
            ver = (r.stderr or r.stdout).splitlines()[0] if (r.stderr or r.stdout) else ""
        check(path is not None, tool, ver or "not installed (apk add openssh-client rsync)")
    try:
        check(True, "control sockets", control_dir())
    except ToolError as e:
        check(False, "control sockets", str(e))
    shims = default_shim_dir()
    if any(n for n in _listdir(shims) if not n.startswith(".")):
        first = os.environ.get("PATH", "").split(os.pathsep)[0]
        check(os.path.realpath(first) == os.path.realpath(shims), "shims first on PATH",
              shims if os.path.realpath(first) == os.path.realpath(shims) else f"PATH starts with {first}")
    policy = None
    try:
        policy = load_project()
        check(True, "project", policy.root if policy else "(not inside a project)")
    except ToolError as e:
        check(False, "project policy", str(e))
    if policy:
        for n in policy.env_forward:
            if SECRET_RE.search(n):
                print(f"[--] env.forward lists {n}, which looks like a secret")
    try:
        host = resolve_host(args.host, policy)
    except ToolError as e:
        check(False, "host", str(e))
        return 1
    if host is None:
        check(False, "host", f"none configured; run `{PROG} setup HOST`")
        return 1
    conn = Connection(host)
    t0 = time.monotonic()
    up = conn.check(fresh=True)
    check(up, f"connect {host.name}", f"{(time.monotonic() - t0) * 1000:.0f} ms" if up else conn.last_error())
    if not up:
        return 1
    install_helper(host, force=True)
    r = subprocess.run(host.remote("probe"), stdin=subprocess.DEVNULL, capture_output=True, text=True)
    info = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
    check(info.get("helper") == "ok", "remote helper", host.helper_path)
    check(bool(info.get("rsync")) and not info.get("rsync", "").startswith("2."), "remote rsync",
          info.get("rsync") or "missing")
    print(f"[--] remote platform: {info.get('arch')} {info.get('os')} {info.get('libc')}, {info.get('cores')} cores")
    print(f"[--] remote tools: tmux={info.get('tmux')} docker={info.get('docker')} podman={info.get('podman')} "
          f"aarch64 emulation={info.get('binfmt_aarch64')}")
    t0 = time.monotonic()
    for _ in range(3):
        subprocess.run(host.ssh_base() + ["-T", host.dest, "true"], stdin=subprocess.DEVNULL)
    print(f"[--] command round trip over the shared connection: {(time.monotonic() - t0) / 3 * 1000:.0f} ms")
    if policy:
        c = container_settings(policy, host, RunDefaults())
        if c:
            ok = info.get(c["runtime"]) == "yes"
            check(ok, f"container runtime {c['runtime']}", c["image"])
            if c.get("platform", "").endswith("arm64") and norm_arch(info.get("arch", "")) != "aarch64":
                check(info.get("binfmt_aarch64") == "yes", "aarch64 emulation for the container",
                      "binfmt_misc has no enabled aarch64 handler; set up qemu-user-static on the host")
    return 1 if problems else 0


def do_clean(args):
    policy = load_project()
    if policy is None and not args.all:
        raise ToolError("not inside a project")
    host = resolve_host(args.host, policy)
    if host is None:
        raise ToolError("no build host configured")
    conn = Connection(host)
    if not conn.check():
        raise ToolError(f"{host.name} unreachable: {conn.last_error()}")
    install_helper(host)
    if args.all:
        r = subprocess.run(host.remote("projects"), stdin=subprocess.DEVNULL, capture_output=True, text=True)
        targets = [ln.split("\t")[0] for ln in r.stdout.splitlines() if ln]
    else:
        targets = [project_id(policy.root)]
    rc = 0
    for pid in targets:
        r = subprocess.run(host.remote("clean", pid), stdin=subprocess.DEVNULL)
        if r.returncode == 0:
            print(f"removed {host.base}/p/{pid} on {host.name}")
            path = os.path.join(state_dir(), "projects", pid, f"{host.name}.json")
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
        else:
            rc = r.returncode
    return rc


def do_sync(args):
    sess = job_context(args)
    sess.exclusive()
    try:
        sess.sync_up(force=True, dry_run=args.dry_run)
    finally:
        sess.lock.release()
    return 0


def do_pull(args):
    sess = job_context(args)
    sess.exclusive()
    try:
        sess.sync_back(back=args.back, max_bytes=args.back_max, report_only=args.dry_run)
    finally:
        sess.lock.release()
    return 0


# ---------------------------------------------------------------- cli

USAGE = f"""usage: {PROG} COMMAND [OPTIONS]

Run commands:
  run [OPTIONS] -- CMD [ARG...]   run CMD on the build host (or locally if it is unreachable)
  start [--name JOB] -- CMD ...   start CMD as a persistent job on the build host
  attach JOB | logs [-f] JOB | stop JOB | wait JOB | jobs
  sync [--dry-run]                mirror the project to the build host now
  pull [--back PATTERN]...        copy remote changes back now

Set up:
  setup DEST [--name NAME] [--port N] [--user U] [--identity FILE] [--base DIR] [--default]
  hosts [--default NAME] [--remove NAME]
  wrap [--dir DIR] NAME...        create shims that send NAME to the build host
  unwrap [--dir DIR] [NAME...]
  status | doctor | clean [--all]

run options:
  --host NAME                 build host (default: policy file, $TERMIOS_REMOTE_HOST, default host)
  --sync auto|always|never    auto skips rsync when nothing changed since the last sync
  --back PATTERN              copy back only files matching PATTERN (repeatable)
  --back-max BYTES            copy-back size limit (default 64 MiB)
  --back-report               report remote changes without copying them
  --no-back                   do not copy anything back
  --tty                       allocate a remote terminal (interactive programs)
  --env NAME                  also forward environment variable NAME (repeatable)
  --image IMAGE | --no-container
  --no-local-fallback         fail instead of running locally when the host is unreachable
  --dry-run                   show what would be synced and run
  --timings                   print phase timings
  -q, --quiet                 do not print where the command runs
"""


class Args:
    pass


def parse_run_opts(argv, allow_name=False):
    a = RunDefaults()
    a.name = None
    a.backend = "auto"
    a.notify = []
    rest = []
    i = 0
    while i < len(argv):
        x = argv[i]

        def val():
            nonlocal i
            if "=" in x and x.startswith("--"):
                return x.split("=", 1)[1]
            i += 1
            if i >= len(argv):
                raise ToolError(f"{x} needs a value")
            return argv[i]

        key = x.split("=", 1)[0] if x.startswith("--") else x
        if x == "--":
            rest = argv[i + 1:]
            break
        elif key == "--host":
            a.host = val()
        elif key == "--sync":
            a.sync = val()
            if a.sync not in ("auto", "always", "never"):
                raise ToolError("--sync must be auto, always or never")
        elif key == "--back":
            a.back = a.back + [val()]
        elif key == "--back-max":
            a.back_max = int(val())
        elif x == "--back-report":
            a.back_report = True
        elif x == "--no-back":
            a.no_back = True
        elif x == "--tty":
            a.tty = True
        elif key == "--env":
            a.env = a.env + [val()]
        elif key == "--image":
            a.image = val()
        elif x == "--no-container":
            a.no_container = True
        elif x in ("--local-if-unreachable",):
            a.local_if_unreachable = True
        elif x == "--no-local-fallback":
            a.local_if_unreachable = False
        elif x == "--dry-run":
            a.dry_run = True
        elif x == "--timings":
            a.timings = True
        elif x in ("-q", "--quiet"):
            global QUIET
            QUIET = True
        elif allow_name and key == "--name":
            a.name = val()
        elif allow_name and key == "--backend":
            a.backend = val()
            if a.backend not in ("auto", "tmux", "nohup"):
                raise ToolError("--backend must be auto, tmux or nohup")
        elif allow_name and key == "--notify":
            a.notify = a.notify + [val()]
        elif x.startswith("-"):
            raise ToolError(f"unknown option {x}")
        else:
            rest = argv[i:]
            break
        i += 1
    if not rest:
        raise ToolError("no command given; use: run [OPTIONS] -- CMD [ARG...]")
    for n in a.env:
        if not ENV_NAME_RE.match(n):
            raise ToolError(f"invalid environment variable name {n!r}")
    return a, rest


def simple_opts(argv, spec):
    """Tiny option parser: spec maps option -> (attr, kind)."""
    a = Args()
    for opt, (attr, kind) in spec.items():
        setattr(a, attr, [] if kind == "list" else (False if kind == "flag" else None))
    a.host = None
    pos = []
    i = 0
    while i < len(argv):
        x = argv[i]
        key = x.split("=", 1)[0] if x.startswith("--") else x
        if key == "--host" or key in spec:
            attr, kind = spec.get(key, ("host", "value"))
            if kind == "flag":
                setattr(a, attr, True)
            else:
                if "=" in x and x.startswith("--"):
                    v = x.split("=", 1)[1]
                else:
                    i += 1
                    if i >= len(argv):
                        raise ToolError(f"{x} needs a value")
                    v = argv[i]
                if kind == "list":
                    getattr(a, attr).append(v)
                elif kind == "int":
                    setattr(a, attr, int(v))
                else:
                    setattr(a, attr, v)
        elif x in ("-q", "--quiet"):
            global QUIET
            QUIET = True
        elif x.startswith("-") and x != "-":
            raise ToolError(f"unknown option {x}")
        else:
            pos.append(x)
        i += 1
    a.pos = pos
    return a


def main(argv):
    global QUIET
    QUIET = os.environ.get("TERMIOS_REMOTE_QUIET") == "1"
    if not argv or argv[0] in ("-h", "--help", "help"):
        sys.stdout.write(USAGE)
        return 0
    cmd, rest = argv[0], argv[1:]
    if cmd in ("--version", "version"):
        print(f"{PROG} {VERSION}")
        return 0
    if cmd == "run":
        a, command = parse_run_opts(rest)
        return do_run(a, command)
    if cmd == "start":
        a, command = parse_run_opts(rest, allow_name=True)
        return do_start(a, command)
    if cmd == "shim":
        if not rest:
            raise ToolError("shim needs a command name")
        a = Args()
        a.name, a.args = rest[0], rest[1:]
        return do_shim(a)
    if cmd in ("attach", "logs", "stop", "wait"):
        spec = {"-f": ("follow", "flag"), "--follow": ("follow", "flag"), "--pull": ("pull", "flag"),
                "--back": ("back", "list"), "--notify-local": ("notify_local", "value"),
                "--remove": ("remove", "flag")}
        a = simple_opts(rest, spec)
        if len(a.pos) != 1:
            raise ToolError(f"usage: {PROG} {cmd} JOB")
        a.job = a.pos[0]
        if cmd == "attach":
            return job_simple(a, "job-attach", tty=sys.stdin.isatty())
        if cmd == "logs":
            return job_simple(a, "job-logs", *(["follow"] if a.follow else []))
        if cmd == "stop":
            rc = job_simple(a, "job-stop")
            if rc == 0 and a.remove:
                rc = job_simple(a, "job-remove")
            return rc
        return do_wait(a)
    if cmd == "jobs":
        a = simple_opts(rest, {})
        sess = job_context(a)
        r = subprocess.run(sess.host.remote("job-list", sess.pid), stdin=subprocess.DEVNULL,
                           capture_output=True, text=True)
        for ln in r.stdout.splitlines():
            f = ln.split("\t")
            if len(f) == 4:
                print(f"{f[0]}\t{f[3]}\t{f[1]}\t{time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(int(f[2] or 0)))}")
        return r.returncode
    if cmd == "setup":
        spec = {"--name": ("name", "value"), "--port": ("port", "int"), "--user": ("user", "value"),
                "--identity": ("identity", "value"), "--base": ("base", "value"),
                "--ssh-config": ("ssh_config", "value"), "--ssh-option": ("ssh_option", "list"),
                "--default": ("default", "flag")}
        a = simple_opts(rest, spec)
        if len(a.pos) != 1:
            raise ToolError(f"usage: {PROG} setup DEST [OPTIONS]")
        a.dest = a.pos[0]
        if not DEST_RE.match(a.dest) or a.dest.startswith("-"):
            raise ToolError(f"unsupported ssh destination {a.dest!r}; use an alias from ~/.ssh/config")
        return do_setup(a)
    if cmd == "hosts":
        a = simple_opts(rest, {"--default": ("default", "value"), "--remove": ("remove", "value")})
        return do_hosts(a)
    if cmd == "wrap":
        a = simple_opts(rest, {"--dir": ("dir", "value")})
        a.names = a.pos
        if not a.names:
            raise ToolError(f"usage: {PROG} wrap NAME...")
        return do_wrap(a)
    if cmd == "unwrap":
        a = simple_opts(rest, {"--dir": ("dir", "value")})
        a.names = a.pos
        return do_unwrap(a)
    if cmd == "status":
        return do_status(simple_opts(rest, {}))
    if cmd == "doctor":
        return do_doctor(simple_opts(rest, {}))
    if cmd == "clean":
        return do_clean(simple_opts(rest, {"--all": ("all", "flag")}))
    if cmd == "sync":
        return do_sync(simple_opts(rest, {"--dry-run": ("dry_run", "flag")}))
    if cmd == "pull":
        return do_pull(simple_opts(rest, {"--back": ("back", "list"), "--back-max": ("back_max", "int"),
                                          "--dry-run": ("dry_run", "flag")}))
    raise ToolError(f"unknown command {cmd!r}; see `{PROG} --help`")


def entry():
    try:
        sys.exit(main(sys.argv[1:]))
    except ToolError as e:
        sys.stderr.write(f"{PROG}: {e}\n")
        sys.exit(EXIT_TOOL)
    except KeyboardInterrupt:
        sys.exit(130)
    except BrokenPipeError:
        sys.exit(141)
