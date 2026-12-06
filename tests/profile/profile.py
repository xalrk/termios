#!/usr/bin/env python3
"""Profile the ish interpreter on JavaScript runtimes, Git, ripgrep and shells.

Subcommands:
  run      run each workload three ways: under `perf record` with the profiling
           build, once with the counters build (ISH_PROFILE_COUNTERS and
           ISH_ARM64_BLOCK_STATS), and natively in a chroot of the same guest
  analyze  turn the perf data and counters into per-workload reports, a JSON
           summary and a Markdown summary

Standard library only. `run` needs passwordless sudo for the native chroot.
"""

import argparse
import collections
import json
import os
import re
import resource
import shlex
import subprocess
import sys
import time

PATH = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
PRELUDE = f"export PATH={PATH} HOME=/root LANG=C.UTF-8 TERM=dumb NO_COLOR=1; cd /bench || exit 99; "
# The guest kernel adds these to every node and bun execve (kernel/exec.c);
# the native runs add them explicitly so both sides run the same engine mode.
NODE_GUEST_FLAGS = "--jitless --no-lazy --max-old-space-size=512"
JSC_GUEST_ENV = ("BUN_JSC_numberOfGCMarkers=1 BUN_JSC_useConcurrentGC=0 BUN_JSC_useFTLJIT=0 "
                 "JSC_numberOfGCMarkers=1 JSC_useConcurrentGC=0 JSC_useFTLJIT=0")
NODE_JIT_FLAGS = "--no-lazy --max-old-space-size=512"
# A large, generic, open-source download (Node.js release tarball, 30 MB).
DOWNLOAD_URL = "https://nodejs.org/dist/v24.14.1/node-v24.14.1-linux-arm64.tar.xz"
SMALL_DOWNLOAD_URL = "https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/alpine-minirootfs-3.24.2-aarch64.tar.gz"
CRASH = re.compile(r"SAFETY-VALVE|Segmentation fault|Bun has crashed|[Ii]llegal instruction|"
                   r"page fault on|Assertion failed|HOST CRASH|GUEST_FATAL|^Aborted", re.M)

# id, group, guest command, native command (None: same), timeout seconds
WORKLOADS = [
    ("startup-bun", "startup", "for i in $(seq 10); do bun --version; done", None, 180),
    ("startup-node", "startup", "for i in $(seq 10); do node --version; done", None, 240),
    # JIT on versus off at start-up. Guest defaults: node gets --jitless --no-lazy
    # --max-old-space-size=512 from kernel/exec.c; the -jit variant disables that
    # injection and passes the same flags except --jitless. Bun's JIT is on by
    # default; BUN_JSC_useJIT=0 turns it off.
    ("startup-node-eval", "startup", "for i in 1 2 3; do node -e 'console.log(1)'; done",
     f"for i in 1 2 3; do node {NODE_GUEST_FLAGS} -e 'console.log(1)'; done", 300),
    ("startup-node-eval-jit", "startup",
     f"for i in 1 2 3; do ISH_NODE_NO_ARG_INJECTION=1 node {NODE_JIT_FLAGS} -e 'console.log(1)'; done",
     f"for i in 1 2 3; do node {NODE_JIT_FLAGS} -e 'console.log(1)'; done", 300),
    ("startup-bun-eval", "startup", "for i in 1 2 3; do bun -e 'console.log(1)'; done", None, 300),
    ("startup-bun-eval-nojit", "startup", "for i in 1 2 3; do BUN_JSC_useJIT=0 bun -e 'console.log(1)'; done",
     None, 300),
    ("parse-bun", "parse", "bun load.mjs /bench/bundle.mjs", None, 600),
    ("parse-node", "parse", "node load.mjs /bench/bundle.mjs",
     f"node {NODE_GUEST_FLAGS} load.mjs /bench/bundle.mjs", 900),
    ("parse-node-lazy", "parse",
     "ISH_NODE_NO_ARG_INJECTION=1 node --jitless load.mjs /bench/bundle.mjs",
     "node --jitless load.mjs /bench/bundle.mjs", 600),
    ("cpu-bun-nojit", "cpu", "BUN_JSC_useJIT=0 bun cpu.js 400", None, 600),
    ("cpu-bun-jit", "cpu", "bun cpu.js 400", None, 600),
    ("cpu-node-jitless", "cpu", "node cpu.js 400", f"node {NODE_GUEST_FLAGS} cpu.js 400", 600),
    ("cpu-node-jit", "cpu", f"ISH_NODE_NO_ARG_INJECTION=1 node {NODE_JIT_FLAGS} cpu.js 400",
     f"node {NODE_JIT_FLAGS} cpu.js 400", 600),
    ("git-status", "tools",
     "cd /bench/repo && git status --porcelain | wc -l && git status --porcelain | wc -l", None, 300),
    ("git-log", "tools",
     "cd /bench/history && git log --oneline > /tmp/o.txt && git log -p -n 40 > /tmp/l.txt && "
     "stat -c %s /tmp/o.txt /tmp/l.txt", None, 600),
    ("pigz", "compress", "pigz -p 1 -6 -c part8m.txt > /tmp/p.gz && pigz -d -c /tmp/p.gz > /tmp/p.out && "
     "stat -c %s /tmp/p.out", None, 600),
    ("zstd", "compress", "zstd -q -3 -T1 -c part8m.txt > /tmp/p.zst && zstd -q -d -c /tmp/p.zst > /tmp/p.out && "
     "stat -c %s /tmp/p.out", None, 600),
    ("curl-https", "network", f"curl -sS -o /dev/null -w '%{{size_download}} %{{speed_download}}\\n' {DOWNLOAD_URL}",
     None, 600),
    ("ripgrep", "tools",
     # rg aborts when its stdio is a host file (see the census); give it guest files.
     "for i in 1 2 3; do rg -j1 -c static /bench/repo </dev/null >/tmp/rg.out 2>&1; done; "
     "rg -j1 -i --stats 'tlb_[a-z]+' /bench/repo </dev/null >/tmp/rg.out 2>&1; tail -3 /tmp/rg.out", None, 300),
    ("ripgrep-threads", "tools", "rg -c static /bench/repo </dev/null >/tmp/rg.out 2>&1; wc -l < /tmp/rg.out",
     None, 300),
    ("fork-exec", "shell",
     "i=0; while [ $i -lt 200 ]; do /bin/true; i=$((i+1)); done; "
     "for j in $(seq 50); do echo $j | cat | wc -c >/dev/null; done; echo $i $j", None, 300),
    ("threads-node", "threads", "node workers.js 4 600",
     f"node {NODE_GUEST_FLAGS} workers.js 4 600", 600),
    ("threads-bun", "threads", "bun workers.js 4 600", None, 600),
    # pthread_create and join, one after another: glibc maps a 128 MiB stack
    # (RLIMIT_STACK) for each thread, musl 128 KiB.
    ("threads-create-glibc", "threads", "./thread-create-glibc 100", None, 600),
    ("threads-create-musl", "threads", "./thread-create-musl 100", None, 300),
]

# JavaScriptCore tier choices under the interpreter, run only when named
# (--only): the JIT tiers compile in the guest, so their cost and payoff differ
# from native. Not part of the default profile run.
JSC_VARIANTS = [("nojit", "BUN_JSC_useJIT=0"), ("nodfg", "BUN_JSC_useDFGJIT=0"),
                ("noftl", "BUN_JSC_useFTLJIT=0"), ("ftl", "BUN_JSC_useFTLJIT=1"),
                ("noconc", "BUN_JSC_useConcurrentJIT=0")]
OPTIONAL_WORKLOADS = [
    (f"jsc-{kind}-{name}", "jsc", f"{env} {cmd}", None, timeout)
    for kind, cmd, timeout in (("cpu", "bun cpu.js 400", 600),
                               ("parse", "bun load.mjs /bench/bundle.mjs", 900),
                               ("threads", "bun workers.js 4 600", 600))
    for name, env in JSC_VARIANTS
] + [
    # File metadata walks (the fakefs metadata cache), and a shell loop that
    # touches no files, run only when named.
    ("meta-rg-files", "meta", "rg --files /usr </dev/null >/tmp/rgf.out 2>&1; wc -l < /tmp/rgf.out", None, 300),
    ("meta-find", "meta", "find /usr -type f | wc -l", None, 300),
    ("meta-ls-lR", "meta", "ls -lR /usr/lib > /dev/null; echo done", None, 300),
    ("meta-rg-files-repo", "meta", "rg --files /bench </dev/null >/tmp/rgf.out 2>&1; wc -l < /tmp/rgf.out", None, 300),
    ("meta-find-repo", "meta", "find /bench -type f | wc -l", None, 300),
    ("meta-ls-lR-repo", "meta", "ls -lR /bench > /dev/null; echo done", None, 300),
    ("meta-compute", "meta", "i=0; while [ $i -lt 300000 ]; do i=$((i+1)); done; echo $i", None, 300),
    # Short processes as a coding agent starts them for each tool call (the
    # shared translation cache), run only when named.
    ("agent-sh-true", "agent", "i=0; while [ $i -lt 100 ]; do sh -c true; i=$((i+1)); done; echo $i", None, 300),
    ("agent-coreutils", "agent",
     "for i in $(seq 20); do ls -la /bench/repo | sort -k5 -n | tail -3 | wc -l; head -c 300 /bench/cpu.js | "
     "grep -c function; basename /a/b/c; date +%s | cut -c1-3; done >/tmp/cu.out; wc -l < /tmp/cu.out", None, 300),
    ("agent-git", "agent",
     "cd /bench/repo && git status --porcelain >/dev/null && for i in 1 2 3 4 5; do git status --porcelain | wc -l; "
     "git log -1 --format=%h; git diff --stat | tail -1; git rev-parse HEAD; done", None, 600),
    ("agent-rg-files", "agent",
     "for i in 1 2 3 4 5; do rg --files /bench/repo </dev/null >/tmp/rgf.out 2>&1; done; wc -l < /tmp/rgf.out",
     None, 300),
    ("agent-bun-eval", "agent", "for i in 1 2 3 4 5; do bun -e 'console.log(1)'; done", None, 300),
    ("agent-node-eval", "agent", "for i in 1 2 3; do node -e 'console.log(1)'; done", None, 300),
]
ALL_WORKLOADS = WORKLOADS + OPTIONAL_WORKLOADS


# Smaller runs for the exact block profile (every block entry goes through the
# C dispatcher there, so it is several times slower).
HLE_WORKLOADS = [
    # The first status after the tree was copied in re-hashes every file
    # (stat data differs); the second one sees a refreshed index.
    ("git-status-cold", "cd /bench/repo && git status --porcelain | wc -l"),
    ("git-status", "cd /bench/repo && git status --porcelain | wc -l"),
    ("git-log", "cd /bench/history && git log --oneline > /tmp/o.txt && git log -p -n 20 > /tmp/l.txt && "
                "stat -c %s /tmp/o.txt /tmp/l.txt"),
    ("ripgrep", "rg -j1 -c static /bench/repo </dev/null >/tmp/rg.out 2>&1; tail -1 /tmp/rg.out"),
    ("pigz", "pigz -p 1 -6 -c part2m.txt > /tmp/p.gz && pigz -d -c /tmp/p.gz > /tmp/p.out && stat -c %s /tmp/p.out"),
    ("zstd", "zstd -q -3 -T1 -c part2m.txt > /tmp/p.zst && zstd -q -d -c /tmp/p.zst > /tmp/p.out && "
             "stat -c %s /tmp/p.out"),
    ("curl-https", f"curl -sS -o /dev/null -w '%{{size_download}}\\n' {SMALL_DOWNLOAD_URL}"),
    ("startup-node-eval", "node -e 'console.log(1)'"),
    ("startup-bun-eval", "bun -e 'console.log(1)'"),
    ("cpu-node-jitless", "node cpu.js 60"),
    ("cpu-bun-nojit", "BUN_JSC_useJIT=0 bun cpu.js 60"),
]


def guest_script(cmd):
    return f"{PRELUDE}{{ {cmd}; }}; printf '\\n__STATUS:%s\\n' $?"


def timed(argv, env, log_path):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.monotonic()
    with open(log_path, "wb") as log:
        proc = subprocess.run(argv, env=env, stdout=log, stderr=subprocess.STDOUT)
    wall = time.monotonic() - start
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    with open(log_path, "rb") as log:
        text = log.read().decode("utf-8", "replace")
    ok = proc.returncode == 0 and "\n__STATUS:0" in text and not CRASH.search(text)
    return {
        "ok": ok,
        "rc": proc.returncode,
        "wall_s": round(wall, 3),
        "user_s": round(after.ru_utime - before.ru_utime, 3),
        "sys_s": round(after.ru_stime - before.ru_stime, 3),
        "maxrss_mib": round(after.ru_maxrss / 1024, 1),
        "tail": text[-600:],
    }


def cmd_run(args):
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    only = set(args.only.split(",")) if args.only else None
    results_path = os.path.join(out, "results.json")
    results = {}
    if os.path.exists(results_path):
        with open(results_path) as f:
            results = json.load(f)
    base_env = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
                "LANG": "C.UTF-8", "TERM": "dumb"}
    for wid, group, cmd, native_cmd, timeout in WORKLOADS:
        if only and wid not in only:
            continue
        res = {"group": group, "command": cmd}
        script = guest_script(cmd)
        if args.ish_prof:
            data = os.path.join(out, f"{wid}.perf.data")
            argv = ["perf", "record", "-B", "-e", args.event, "-F", str(args.freq), "-g", "-o", data, "--",
                    "timeout", "-k", "10", str(timeout), args.ish_prof, "-f", args.fakefs, "/bin/sh", "-c", script]
            res["perf"] = timed(argv, base_env, os.path.join(out, f"{wid}.perf.log"))
            print(f"{wid}: perf {res['perf']['wall_s']}s ok={res['perf']['ok']}", flush=True)
        if args.ish_count:
            env = dict(base_env, ISH_PROFILE_COUNTERS_FILE=os.path.join(out, f"{wid}.counters"),
                       ISH_ARM64_BLOCK_STATS="1")
            argv = ["timeout", "-k", "10", str(timeout), args.ish_count, "-f", args.fakefs, "/bin/sh", "-c", script]
            res["counters"] = timed(argv, env, os.path.join(out, f"{wid}.counters.log"))
            print(f"{wid}: counters {res['counters']['wall_s']}s ok={res['counters']['ok']}", flush=True)
        if args.native:
            ncmd = native_cmd or cmd
            if "bun " in ncmd:
                ncmd = f"export {JSC_GUEST_ENV}; {ncmd}"
            argv = ["sudo", "timeout", "-k", "10", str(timeout), "chroot", args.native,
                    "/usr/bin/env", "-i", f"PATH={PATH}", "HOME=/root", "/bin/sh", "-c", guest_script(ncmd)]
            res["native"] = timed(argv, base_env, os.path.join(out, f"{wid}.native.log"))
            print(f"{wid}: native {res['native']['wall_s']}s ok={res['native']['ok']}", flush=True)
        results[wid] = res
        with open(results_path, "w") as f:
            json.dump(results, f, indent=2)


def cmd_blockprof(args):
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    env = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
           "LANG": "C.UTF-8", "TERM": "dumb"}
    results = {}
    for wid, cmd in HLE_WORKLOADS:
        if args.only and wid not in args.only.split(","):
            continue
        prof = os.path.join(out, f"{wid}.blocks")
        argv = ["timeout", "-k", "10", str(args.timeout), args.ish, "-f", args.fakefs, "/bin/sh", "-c", guest_script(cmd)]
        r = timed(argv, dict(env, ISH_BLOCK_PROF_FILE=prof), os.path.join(out, f"{wid}.blocks.log"))
        r["command"] = cmd
        results[wid] = r
        print(f"{wid}: {r['wall_s']}s ok={r['ok']}", flush=True)
    with open(os.path.join(out, "blockprof.json"), "w") as f:
        json.dump(results, f, indent=1)


def cmd_reps(args):
    """Run workloads round-robin with one binary and report median wall times."""
    import statistics
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    env = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
           "LANG": "C.UTF-8", "TERM": "dumb"}
    wanted = args.only.split(",")
    table = {w[0]: w for w in ALL_WORKLOADS}
    samples = collections.defaultdict(list)
    fails = collections.Counter()
    for rep_i in range(args.reps + 1):
        for wid in wanted:
            _, _, cmd, _, timeout = table[wid]
            argv = ["timeout", "-k", "10", str(timeout), args.ish, "-f", args.fakefs, "/bin/sh", "-c", guest_script(cmd)]
            r = timed(argv, env, os.path.join(out, f"reps-{wid}.log"))
            if not r["ok"]:
                fails[wid] += 1
            elif rep_i > 0:
                samples[wid].append(r["wall_s"])
            print(f"{wid} rep {rep_i}: {r['wall_s']}s ok={r['ok']}", flush=True)
    rows = {}
    lines = [f"{args.reps} runs per workload after one warm-up, round-robin, binary `{args.label}`.", "",
             "| Workload | Command | Median s | Min s | Max s | Failures |", "|---|---|---:|---:|---:|---:|"]
    for wid in wanted:
        v = samples[wid]
        rows[wid] = {"samples": v, "failures": fails[wid], "command": table[wid][2],
                     "median": statistics.median(v) if v else None}
        lines.append(f"| {wid} | `{table[wid][2]}` | " +
                     (f"{statistics.median(v):.3f} | {min(v):.3f} | {max(v):.3f}" if v else "- | - | -") +
                     f" | {fails[wid]} |")
    with open(os.path.join(out, "reps.json"), "w") as f:
        json.dump(rows, f, indent=1)
    with open(os.path.join(out, "reps.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


def cmd_multi(args):
    """Round-robin several builds (label=path) over workloads; report medians."""
    import statistics
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    env = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
           "LANG": "C.UTF-8", "TERM": "dumb"}
    bins = [b.split("=", 1) for b in args.bins]
    table = {w[0]: w for w in ALL_WORKLOADS}
    wanted = args.only.split(",")
    samples = collections.defaultdict(list)
    fails = collections.Counter()
    for rep_i in range(args.reps + 1):
        order = bins if rep_i % 2 == 0 else list(reversed(bins))
        for wid in wanted:
            _, _, cmd, _, timeout = table[wid]
            for label, path in order:
                argv = ["timeout", "-k", "10", str(timeout), path, "-f", args.fakefs, "/bin/sh", "-c", guest_script(cmd)]
                r = timed(argv, env, os.path.join(out, f"multi-{label}-{wid}.log"))
                if not r["ok"]:
                    fails[(label, wid)] += 1
                elif rep_i > 0:
                    samples[(label, wid)].append(r["wall_s"])
                print(f"{wid} {label} rep {rep_i}: {r['wall_s']}s ok={r['ok']}", flush=True)
    lines = [f"Median wall seconds, {args.reps} round-robin runs after one warm-up (order alternates).", "",
             "| Build | " + " | ".join(wanted) + " |", "|---|" + "---:|" * len(wanted)]
    rows = {}
    for label, _ in bins:
        cells = []
        for wid in wanted:
            v = samples[(label, wid)]
            m = statistics.median(v) if v else None
            rows.setdefault(label, {})[wid] = {"samples": v, "median": m, "failures": fails[(label, wid)]}
            cells.append(f"{m:.3f}" if m is not None else f"FAIL({fails[(label, wid)]})")
        lines.append(f"| {label} | " + " | ".join(cells) + " |")
    with open(os.path.join(out, "multi.json"), "w") as f:
        json.dump(rows, f, indent=1)
    with open(os.path.join(out, "multi.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


def cmd_ab(args):
    """Alternate two binaries on the same workloads and compare wall times."""
    import statistics
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    only = set(args.only.split(",")) if args.only else None
    env = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
           "LANG": "C.UTF-8", "TERM": "dumb"}
    binaries = {"a": args.a, "b": args.b}
    rows = {}
    for wid, group, cmd, _, timeout in (ALL_WORKLOADS if only else WORKLOADS):
        if only and wid not in only:
            continue
        samples = {"a": [], "b": [], "a_cpu": [], "b_cpu": []}
        failures = 0
        log = os.path.join(out, f"ab-{wid}.log")
        for rep in range(args.reps + 1):
            order = ("a", "b") if rep % 2 == 0 else ("b", "a")
            for key in order:
                argv = ["timeout", "-k", "10", str(timeout), binaries[key], "-f", args.fakefs,
                        "/bin/sh", "-c", guest_script(cmd)]
                r = timed(argv, env, log)
                if not r["ok"]:
                    failures += 1
                    print(f"{wid} {key} rep {rep} FAILED: {r['tail'][-300:]}", flush=True)
                    continue
                if rep == 0:
                    continue  # warm-up pair
                samples[key].append(r["wall_s"])
                samples[key + "_cpu"].append(r["user_s"] + r["sys_s"])
        a, b = samples["a"], samples["b"]
        row = {"a": a, "b": b, "a_cpu": samples["a_cpu"], "b_cpu": samples["b_cpu"], "failures": failures}
        if a and b:
            ma, mb = statistics.median(a), statistics.median(b)
            pairs = [(x - y) / x * 100 for x, y in zip(a, b)]
            row.update({"median_a": ma, "median_b": mb, "change_pct": round((mb - ma) / ma * 100, 2),
                        "faster_pairs": sum(1 for d in pairs if d > 0), "pairs": len(pairs),
                        "mean_paired_gain_pct": round(statistics.mean(pairs), 2),
                        "median_cpu_a": statistics.median(samples["a_cpu"]),
                        "median_cpu_b": statistics.median(samples["b_cpu"])})
        rows[wid] = row
        print(f"{wid}: {json.dumps({k: v for k, v in row.items() if not isinstance(v, list)})}", flush=True)
        with open(os.path.join(out, "ab.json"), "w") as f:
            json.dump(rows, f, indent=1)
    lines = [f"A = `{args.a_label}`, B = `{args.b_label}`; {args.reps} alternating pairs after one warm-up pair.", "",
             "| Workload | A median s | B median s | Change | B faster pairs | Mean paired gain | CPU A s | CPU B s |",
             "|---|---:|---:|---:|---:|---:|---:|---:|"]
    for wid, r in rows.items():
        if "median_a" in r:
            lines.append(f"| {wid} | {r['median_a']:.3f} | {r['median_b']:.3f} | {r['change_pct']:+.2f}% | "
                         f"{r['faster_pairs']}/{r['pairs']} | {r['mean_paired_gain_pct']:+.2f}% | "
                         f"{r['median_cpu_a']:.2f} | {r['median_cpu_b']:.2f} |")
        else:
            lines.append(f"| {wid} | - | - | failed ({r['failures']}) | | | | |")
    with open(os.path.join(out, "ab.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


CACHE_LINE = re.compile(r"^ARM64_SHARED_CACHE mode=(\S+) (.*)$", re.M)


def parse_cache_stats(text):
    m = None
    for m in CACHE_LINE.finditer(text):
        pass
    if m is None:
        return None
    stats = {"mode": m.group(1)}
    for kv in m.group(2).split():
        k, _, v = kv.partition("=")
        stats[k] = int(v)
    return stats


def cmd_census(args):
    """Shared translation cache measurement: per workload, the median wall
    time with the cache off, then one run in census mode (every block is
    translated, looked up in the cache and compared, never reused), reading
    the ARM64_SHARED_CACHE counters the emulator prints when init exits."""
    import statistics
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    base = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
            "LANG": "C.UTF-8", "TERM": "dumb"}
    table = {w[0]: w for w in ALL_WORKLOADS}
    rows = {}
    for wid in args.only.split(","):
        _, _, cmd, _, timeout = table[wid]
        argv = ["timeout", "-k", "10", str(timeout), args.ish, "-f", args.fakefs, "/bin/sh", "-c", guest_script(cmd)]
        walls = []
        for rep in range(args.reps + 1):
            r = timed(argv, dict(base, ISH_ARM64_SHARED_CACHE="0"), os.path.join(out, f"census-{wid}-off.log"))
            if r["ok"] and rep > 0:
                walls.append(r["wall_s"])
        stats_path = os.path.join(out, f"census-{wid}.stats")
        if os.path.exists(stats_path):
            os.unlink(stats_path)
        env = dict(base, ISH_ARM64_SHARED_CACHE="census", ISH_ARM64_SHARED_CACHE_STATS=stats_path)
        r = timed(argv, env, os.path.join(out, f"census-{wid}.log"))
        stats = None
        if os.path.exists(stats_path):
            with open(stats_path, errors="replace") as f:
                stats = parse_cache_stats(f.read())
        rows[wid] = {"wall_off": walls, "wall_off_median": statistics.median(walls) if walls else None,
                     "census_wall": r["wall_s"], "census_ok": r["ok"], "stats": stats}
        print(f"{wid}: off {walls} census {r['wall_s']}s ok={r['ok']} {stats}", flush=True)
    with open(os.path.join(out, "census.json"), "w") as f:
        json.dump(rows, f, indent=1)
    cols = ["Workload", "wall s (off)", "blocks", "guest KiB", "stream KiB", "translate ms", "% of wall",
            "hits", "% blocks hit", "from other process", "same/diff", "saved ms", "reuse ms", "miss+insert ms",
            "net gain %"]
    lines = ["Census: every block translated and compared with the cache, never reused; wall from cache-off runs "
             f"(median of {args.reps}). saved = translation time of the blocks that hit; reuse = their lookup, "
             "comparison and copy; miss+insert = lookups that missed plus keeping new entries. net gain = "
             "(saved - reuse - miss+insert) / wall.", "",
             "| " + " | ".join(cols) + " |", "|---|" + "---:|" * (len(cols) - 1)]
    for wid, row in rows.items():
        st, wall = row["stats"], row["wall_off_median"]
        if not st or not wall:
            lines.append(f"| {wid} | {wall} | " + " | ".join(["-"] * (len(cols) - 2)) + " |")
            continue
        ms = lambda k: st.get(k, 0) / 1e6
        net = ms("hit_compile_ns") - ms("lookup_hit_ns") - ms("lookup_miss_ns") - ms("insert_ns")
        comp = st.get("compiled", 0)
        lines.append("| " + " | ".join([
            wid, f"{wall:.3f}", str(st.get("compiled", 0)), f"{st.get('guest_words', 0) * 4 / 1024:.0f}",
            f"{st.get('code_words', 0) * 8 / 1024:.0f}", f"{ms('compile_ns'):.1f}",
            f"{ms('compile_ns') / 10 / wall:.1f}", str(st.get("hits", 0)),
            f"{100 * st.get('hits', 0) / comp:.1f}" if comp else "-", str(st.get("hits_other_space", 0)),
            f"{st.get('same', 0)}/{st.get('different', 0)}", f"{ms('hit_compile_ns'):.1f}",
            f"{ms('lookup_hit_ns'):.1f}", f"{ms('lookup_miss_ns') + ms('insert_ns'):.1f}",
            f"{net / 10 / wall:.1f}"]) + " |")
    with open(os.path.join(out, "census.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


def cmd_envab(args):
    """Alternate one binary under two environments (NAME=VALUE lists) on the
    same workloads; report each run and the medians."""
    import statistics
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    base = {"PATH": os.environ.get("PATH", PATH), "HOME": os.environ.get("HOME", "/root"),
            "LANG": "C.UTF-8", "TERM": "dumb"}
    envs = {"a": dict(kv.split("=", 1) for kv in args.env_a.split()),
            "b": dict(kv.split("=", 1) for kv in args.env_b.split())}
    table = {w[0]: w for w in ALL_WORKLOADS}
    rows = {}
    for wid in args.only.split(","):
        _, _, cmd, _, timeout = table[wid]
        argv = ["timeout", "-k", "10", str(timeout), args.ish, "-f", args.fakefs, "/bin/sh", "-c", guest_script(cmd)]
        samples = {"a": [], "b": []}
        failures = 0
        for rep in range(args.reps + 1):
            for key in (("a", "b") if rep % 2 == 0 else ("b", "a")):
                r = timed(argv, dict(base, **envs[key]), os.path.join(out, f"envab-{wid}-{key}.log"))
                if not r["ok"]:
                    failures += 1
                    print(f"{wid} {key} rep {rep} FAILED: {r['tail'][-300:]}", flush=True)
                elif rep > 0:
                    samples[key].append(r["wall_s"])
                print(f"{wid} {key} rep {rep}: {r['wall_s']}s ok={r['ok']}", flush=True)
        a, b = samples["a"], samples["b"]
        row = {"a": a, "b": b, "failures": failures}
        if a and b:
            ma, mb = statistics.median(a), statistics.median(b)
            row.update({"median_a": ma, "median_b": mb, "change_pct": round((mb - ma) / ma * 100, 2),
                        "faster_pairs": sum(1 for x, y in zip(a, b) if y < x), "pairs": min(len(a), len(b))})
        rows[wid] = row
    with open(os.path.join(out, "envab.json"), "w") as f:
        json.dump(rows, f, indent=1)
    lines = [f"A = `{args.env_a}`, B = `{args.env_b}`, same binary; {args.reps} alternating pairs after one "
             "warm-up pair (the order alternates).", "",
             "| Workload | A runs s | B runs s | A median | B median | Change | B faster pairs |",
             "|---|---|---|---:|---:|---:|---:|"]
    for wid, r in rows.items():
        if "median_a" in r:
            lines.append(f"| {wid} | {' '.join(f'{x:.3f}' for x in r['a'])} | {' '.join(f'{x:.3f}' for x in r['b'])} | "
                         f"{r['median_a']:.3f} | {r['median_b']:.3f} | {r['change_pct']:+.2f}% | "
                         f"{r['faster_pairs']}/{r['pairs']} |")
        else:
            lines.append(f"| {wid} | - | - | - | - | failed ({r['failures']}) | |")
    with open(os.path.join(out, "envab.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))


# ---------------------------------------------------------------- analysis

GADGET_FILES = ("memory.S", "control.S", "math.S", "bits.S", "crypto.S", "entry.S")
CACHE_RESET_PARENTS = {"cpu_run_to_interrupt", "cpu_step_to_interrupt", "task_run_current", "tlb_flush",
                       "tlb_refresh", "tlb_handle_miss", "handle_read_miss", "handle_write_miss"}
DISPATCH_ASM = {"fiber_enter", "fiber_ret_chain", "fiber_ret", "fiber_exit", "poke",
                "chain_null_gadget", "fiber_ret_chain_memcheck", "fiber_ret_chain_execute"}
MEMORY_ASM = re.compile(r"^(handle_(read|write)_miss|crosspage_(load|store)|segfault_read_cp|segfault_write_cp)")
LIBC_MEM = re.compile(r"^(__)?(memset|memcpy|memmove|memcmp|bzero|__memcpy|__memset|__memmove)")
LOCK_SYM = re.compile(r"^(pthread_(mutex|rwlock|cond|spin)|__pthread_(mutex|rwlock)|__lll_|lll_|___pthread_|"
                      r"__aarch64_(cas|ldadd|swp|ldclr|ldset|ldeor)|futex_|__futex)")
ALLOC_SYM = re.compile(r"^(malloc|free|calloc|realloc|_int_malloc|_int_free|cfree|__libc_(malloc|free|calloc|realloc)|"
                       r"malloc_consolidate|tcache_|unlink_chunk|sysmalloc|_int_realloc)")
FRAME_RE = re.compile(r"^\s+([0-9a-f]+)\s+(.*?)\s+\((.*)\)\s*$")

SRC_CATEGORIES = [
    ("gen.c", "translation"),
    ("asbestos.c", "dispatch"),
    ("tlb.c", "memory"),
    ("kernel_memory.c", "memory"),
    ("kernel_mmap.c", "syscall"),
    ("native_fault", "memory"),
    ("fpu.c", "interpreter"),
    ("crypto_helpers.c", "interpreter"),
    ("helpers.c", "interpreter"),
    ("util_sync.c", "locking"),
    ("kernel_task.c", "dispatch"),
    ("main.c", "memory"),
]


def obj_source(path):
    base = os.path.basename(path)
    if base.endswith(".o"):
        base = base[:-2]
    return base


def load_symbols(build_dir):
    """Map symbol name -> object basename for every object in the build."""
    sym2src = {}
    gadget_objs = []
    for root, _, files in os.walk(build_dir):
        for name in files:
            if not name.endswith(".o"):
                continue
            path = os.path.join(root, name)
            src = obj_source(path)
            try:
                out = subprocess.run(["nm", "--defined-only", path], capture_output=True, text=True).stdout
            except OSError:
                continue
            for line in out.splitlines():
                parts = line.split()
                if len(parts) == 3 and parts[1] in "tTwW":
                    sym2src.setdefault(parts[2], src)
            if any(src.endswith(g) for g in GADGET_FILES) and "gadgets" in src:
                gadget_objs.append(path)
    return sym2src, gadget_objs


def classify_instructions(gadget_objs):
    """Return ({(sym, off): class}, {sym: owner gadget}, {sym: family file})."""
    klass = {}
    owner = {}
    family = {}
    sym_re = re.compile(r"^[0-9a-f]+ <(.+)>:$")
    ins_re = re.compile(r"^\s+([0-9a-f]+):\s+(.*)$")
    for path in gadget_objs:
        fam = obj_source(path).rsplit("_", 1)[-1].replace(".S", "")
        out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", path],
                             capture_output=True, text=True).stdout
        cur = None
        cur_start = 0
        last_gadget = None
        insns = []

        def flush():
            if cur is None:
                return
            in_tlb = False
            in_chain = False
            slow = cur.startswith(("handle_miss_", "segfault_", "crosspage_", "watch_hit_"))
            for i, (off, text) in enumerate(insns):
                c = "other"
                if text.startswith("and\tw8, w7, #0xfff"):
                    in_tlb = True
                if re.match(r"tbnz\tx\d+, #(0x3f|63)", text):
                    in_chain = True
                if slow:
                    c = "slowpath"
                elif in_tlb:
                    c = "tlb"
                    if text.startswith("add\tx7, x10, x7"):
                        in_tlb = False
                elif in_chain:
                    c = "chain"
                    if text.startswith("br\tx8") or text.startswith("b\t"):
                        in_chain = False
                elif "nzcv" in text:
                    c = "flags"
                elif text.startswith("br\tx8") or re.match(r"ldr\tx8, \[x28(, #\d+)?\](, #8|!)", text) or \
                        text.startswith("add\tx28, x28, #0x8"):
                    c = "dispatch"
                elif re.search(r"\[x1(, #|\])", text) or re.search(r"\[x(9|11|13), x\d+, lsl #3\]", text):
                    c = "regfile"
                if c == "other" and i > 0 and insns[i - 1][1].startswith("mrs\tx17, nzcv"):
                    c = "flags"
                if c == "other" and i + 1 < len(insns) and insns[i + 1][1].startswith("msr\tnzcv"):
                    c = "flags"
                if off == 0 and cur.startswith("gadget_"):
                    c = "entry"
                klass[(cur, off)] = c

        for line in out.splitlines():
            m = sym_re.match(line)
            if m:
                flush()
                cur = m.group(1)
                insns = []
                cur_start = None
                if cur.startswith("gadget_"):
                    last_gadget = cur
                owner[cur] = last_gadget if last_gadget and not cur.startswith("gadget_") else cur
                if fam == "entry" and not cur.startswith("gadget_"):
                    owner[cur] = cur
                family[cur] = fam
                continue
            m = ins_re.match(line)
            if m and cur is not None:
                addr = int(m.group(1), 16)
                if cur_start is None:
                    cur_start = addr
                insns.append((addr - cur_start, m.group(2).strip()))
        flush()
    return klass, owner, family


def gadget_family(name, fam):
    n = name[len("gadget_"):] if name.startswith("gadget_") else name
    if re.search(r"(^|_)(ld|st|load|store|ldr|str|ldp|stp|ldx|stx|ld1|st1|ld1r|ld2r|ld3r|ld4r)(\d|_|$)", n) or \
            n.startswith(("atomic", "calc_addr", "fused_adrp_ldr", "simd_load", "simd_store", "dc_zva")):
        return "memory"
    if fam == "math":
        if re.search(r"(_vec|_scalar|_simd|^f|^v|fmov|fcvt|dup_|ins_|umov|movi|^tbl|^tbx|^ext_|addv|cnt_)", n):
            return "fp-simd"
        return "alu"
    return {"memory": "memory", "control": "control", "bits": "alu", "crypto": "crypto",
            "entry": "control"}.get(fam, fam)


def categorize(sym, dso, src, binary_name):
    """Top-level category for a sample whose leaf is (sym, dso)."""
    if dso.startswith("[kernel") or dso == "[vdso]":
        return "kernel"
    if os.path.basename(dso) == binary_name:
        if src is None:
            if LOCK_SYM.match(sym):
                return "locking"
            if sym in DISPATCH_ASM:
                return "dispatch"
            if MEMORY_ASM.match(sym):
                return "memory"
            return "ish-other"
        if src.endswith(GADGET_FILES):
            if src.endswith("entry.S"):
                if sym in DISPATCH_ASM or sym.startswith(("fiber_", "poke", "chain_null")):
                    return "dispatch"
                if MEMORY_ASM.match(sym):
                    return "memory"
            return "interpreter"
        if sym.startswith(("asbestos_invalidate", "fiber_block_disconnect", "fiber_free_jetsam",
                           "fiber_block_compile", "fiber_insert", "fiber_prechain", "fiber_resize_hash")):
            return "translation"
        for key, cat in SRC_CATEGORIES:
            if key in src:
                return cat
        if any(k in src for k in ("kernel_", "fs_", "platform_", "util_")):
            return "syscall"
        return "ish-other"
    if "sqlite" in dso:
        return "syscall"
    if LIBC_MEM.match(sym):
        return "libc-mem"
    if LOCK_SYM.match(sym):
        return "locking"
    if ALLOC_SYM.match(sym):
        return "allocator"
    if "libc" in dso or "ld-linux" in dso:
        return "libc-other"
    return "other"


def parse_perf(data, max_stack=8):
    """Yield (period, [(sym, dso, off)...]) per sample, leaf first."""
    argv = ["perf", "script", "-i", data, "-F", "tid,period,ip,sym,symoff,dso", "--no-inline",
            f"--max-stack={max_stack}"]
    proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
    period = None
    frames = []
    for line in proc.stdout:
        if not line.strip():
            continue
        m = FRAME_RE.match(line)
        if m and line[0] in " \t" and period is not None:
            symoff = m.group(2)
            off = 0
            sm = re.match(r"^(.*)\+0x([0-9a-f]+)$", symoff)
            if sm:
                sym, off = sm.group(1), int(sm.group(2), 16)
            else:
                sym = symoff
            frames.append((sym, m.group(3), off))
            continue
        if period is not None and frames:
            yield period, frames
        nums = re.findall(r"\d+", line)
        period = int(nums[-1]) if len(nums) >= 2 else 1
        frames = []
    if period is not None and frames:
        yield period, frames
    proc.wait()


def syscall_names(source):
    names = {}
    path = os.path.join(source, "kernel/arch/arm64/calls.c")
    try:
        text = open(path).read()
    except OSError:
        return names
    for m in re.finditer(r"\[(\d+)\]\s*=\s*\(syscall_t\)\s*(\w+),?\s*(?://\s*(\S+))?", text):
        num, fn, comment = int(m.group(1)), m.group(2), m.group(3)
        names[num] = comment if fn in ("syscall_stub", "syscall_silent_stub") and comment else fn.replace("sys_", "")
    return names


def load_counters(out, wid):
    counters = collections.Counter()
    syscalls = collections.defaultdict(lambda: [0, 0])
    locks = collections.defaultdict(lambda: [0, 0])
    census = collections.Counter()
    files = 0
    for name in os.listdir(out):
        if not name.startswith(f"{wid}.counters.") or name.endswith(".log"):
            continue
        files += 1
        with open(os.path.join(out, name)) as f:
            for line in f:
                p = line.split()
                if not p or p[0].startswith("#"):
                    continue
                if p[0] == "counter" and len(p) == 3:
                    counters[p[1]] += int(p[2])
                elif p[0] == "syscall" and len(p) == 4:
                    syscalls[int(p[1])][0] += int(p[2])
                    syscalls[int(p[1])][1] += int(p[3])
                elif p[0] == "census" and len(p) == 5:
                    census[(p[1], p[2], p[3])] += int(p[4])
                elif p[0] == "lock" and len(p) == 5:
                    locks[(p[1], p[2])][0] += int(p[3])
                    locks[(p[1], p[2])][1] += int(p[4])
    block_stats = {}
    log = os.path.join(out, f"{wid}.counters.log")
    if os.path.exists(log):
        with open(log, errors="replace") as f:
            for line in f:
                if line.startswith("ARM64_BLOCK_STATS"):
                    block_stats = dict(kv.split("=", 1) for kv in line.split()[1:] if "=" in kv)
    return {"files": files, "counters": dict(counters), "syscalls": {k: v for k, v in syscalls.items()},
            "locks": {f"{k[0]} {k[1]}": v for k, v in locks.items()}, "block_stats": block_stats,
            "census": [[k[0], k[1], k[2], v] for k, v in census.most_common()]}


def pct(part, total):
    return 100.0 * part / total if total else 0.0


def analyze_workload(data, binary_name, sym2src, klass, owner, family):
    total = 0
    cats = collections.Counter()
    leaf_syms = collections.Counter()
    leaf_cat = {}
    kernel_by_user = collections.Counter()
    kernel_syms = collections.Counter()
    gadget_time = collections.Counter()
    gadget_class = collections.defaultdict(collections.Counter)
    insn_class = collections.Counter()
    fam_time = collections.Counter()
    libc_parent = collections.Counter()
    samples = 0
    for period, frames in parse_perf(data):
        samples += 1
        total += period
        sym, dso, off = frames[0]
        src = sym2src.get(sym) if os.path.basename(dso) == binary_name else None
        cat = categorize(sym, dso, src, binary_name)
        leaf_is_gadget = cat == "interpreter" and src is not None and src.endswith(GADGET_FILES)
        label = f"{sym} [{os.path.basename(dso)}]"
        if cat == "kernel":
            kernel_syms[sym] += period
            user = next(((s, d) for s, d, _ in frames[1:] if not d.startswith("[kernel")), None)
            if user:
                usrc = sym2src.get(user[0]) if os.path.basename(user[1]) == binary_name else None
                ucat = categorize(user[0], user[1], usrc, binary_name)
                if ucat in ("libc-mem", "libc-other", "allocator"):
                    ucat = "syscall" if ucat == "libc-other" else ucat
                kernel_by_user[ucat] += period
                cat = f"kernel:{ucat}"
            else:
                kernel_by_user["kernel-only"] += period
                cat = "kernel:kernel-only"
        elif cat in ("libc-mem", "libc-other"):
            parent = next(((s, d) for s, d, _ in frames[1:] if os.path.basename(d) == binary_name), None)
            if parent:
                pcat = categorize(parent[0], parent[1], sym2src.get(parent[0]), binary_name)
                libc_parent[f"{sym} <- {parent[0]}"] += period
                cat = pcat if pcat not in ("ish-other",) else cat
                # Frame-pointer unwinding skips the caller of a leaf libc
                # routine; under the dispatcher these are the block-cache,
                # return-cache and TLB clears.
                if parent[0] in CACHE_RESET_PARENTS:
                    cat = "cache-reset"
        if leaf_is_gadget:
            g = owner.get(sym, sym)
            gadget_time[g] += period
            c = klass.get((sym, off), "other")
            gadget_class[g][c] += period
            insn_class[c] += period
            fam_time[gadget_family(g, family.get(sym, ""))] += period
        leaf_syms[label] += period
        leaf_cat[label] = cat
        cats[cat] += period

    # Requested split: dispatch, memory/TLB, syscall emulation, locking, host kernel.
    split = collections.Counter()
    split["interpreter dispatch"] = cats["dispatch"] + insn_class["dispatch"] + insn_class["entry"] + \
        insn_class["chain"]
    split["memory access and TLB"] = cats["memory"] + insn_class["tlb"] + cats["kernel:interpreter"] + \
        cats["kernel:memory"]
    split["guest flags (NZCV)"] = insn_class["flags"]
    split["guest register file"] = insn_class["regfile"]
    split["gadget compute"] = insn_class["other"] + insn_class["slowpath"]
    split["translation and invalidation"] = cats["translation"]
    split["block/TLB cache clears"] = cats["cache-reset"]
    split["syscall emulation"] = cats["syscall"]
    split["locking and atomics"] = cats["locking"] + cats["kernel:locking"]
    split["host kernel (syscall work)"] = sum(v for k, v in cats.items() if k.startswith("kernel:")) - \
        cats["kernel:interpreter"] - cats["kernel:memory"] - cats["kernel:locking"]
    split["allocator"] = cats["allocator"]
    split["other"] = total - sum(split.values())

    def table(counter, n):
        return [(k, round(pct(v, total), 2)) for k, v in counter.most_common(n)]

    gadgets = []
    for g, v in gadget_time.most_common(30):
        cls = gadget_class[g]
        gadgets.append({
            "gadget": g, "pct": round(pct(v, total), 2),
            "family": gadget_family(g, family.get(g, "")),
            "split": {k: round(pct(x, v), 1) for k, x in cls.most_common()},
        })
    return {
        "samples": samples,
        "split_pct": {k: round(pct(v, total), 2) for k, v in split.items()},
        "categories_pct": table(cats, 40),
        "top_symbols": [(k, p, leaf_cat[k]) for k, p in table(leaf_syms, 30)],
        "kernel_symbols": table(kernel_syms, 12),
        "kernel_by_user_pct": table(kernel_by_user, 10),
        "gadget_instruction_classes_pct": table(insn_class, 10),
        "gadget_families_pct": table(fam_time, 10),
        "hot_gadgets": gadgets,
        "libc_callers": table(libc_parent, 12),
    }


def fmt_ns(ns):
    return f"{ns / 1e6:.1f} ms"


def report_md(wid, res, prof, cnt, names):
    lines = [f"## {wid}", "", f"`{res.get('command', '')}`", ""]
    runs = []
    for kind in ("perf", "counters", "native"):
        r = res.get(kind)
        if r:
            runs.append(f"{kind}: {r['wall_s']} s wall, {r['user_s']} s user, {r['sys_s']} s sys, "
                        f"{'ok' if r['ok'] else 'FAILED rc=' + str(r['rc'])}")
    lines += [f"- {r}" for r in runs] + [""]
    if prof:
        lines += [f"Samples: {prof['samples']}", "", "| Time split | % |", "|---|---:|"]
        lines += [f"| {k} | {v:.1f} |" for k, v in sorted(prof["split_pct"].items(), key=lambda kv: -kv[1])]
        lines += ["", "| # | Symbol | % | Category |", "|---:|---|---:|---|"]
        lines += [f"| {i + 1} | `{s}` | {p:.2f} | {c} |" for i, (s, p, c) in enumerate(prof["top_symbols"])]
        lines += ["", "Gadget instruction classes (% of all samples): " +
                  ", ".join(f"{k} {v:.1f}" for k, v in prof["gadget_instruction_classes_pct"])]
        lines += ["", "Gadget families: " + ", ".join(f"{k} {v:.1f}" for k, v in prof["gadget_families_pct"])]
        lines += ["", "| Hot gadget | % | Family | Split inside the gadget |", "|---|---:|---|---|"]
        lines += [f"| `{g['gadget']}` | {g['pct']:.2f} | {g['family']} | " +
                  ", ".join(f"{k} {v:.0f}" for k, v in g["split"].items()) + " |" for g in prof["hot_gadgets"]]
        lines += ["", "Host kernel by user-space caller: " +
                  ", ".join(f"{k} {v:.1f}" for k, v in prof["kernel_by_user_pct"])]
        lines += ["", "Top kernel symbols: " + ", ".join(f"`{k}` {v:.1f}" for k, v in prof["kernel_symbols"])]
        lines += ["", "libc memory/other functions by caller: " +
                  ", ".join(f"`{k}` {v:.1f}" for k, v in prof["libc_callers"])]
    if cnt and cnt["files"]:
        c = cnt["counters"]
        lines += ["", "Counters (counters build, summed over host processes):", ""]
        lines += ["```"] + [f"{k} {v}" for k, v in sorted(c.items())] + ["```"]
        if cnt["block_stats"]:
            lines += ["", "Block stats (first guest exit): " +
                      " ".join(f"{k}={v}" for k, v in cnt["block_stats"].items())]
        sc = sorted(cnt["syscalls"].items(), key=lambda kv: -kv[1][1])
        lines += ["", "| Syscall | Calls | Time | Mean |", "|---|---:|---:|---:|"]
        for num, (n, ns) in sc[:20]:
            lines.append(f"| {names.get(num, '?')} ({num}) | {n} | {fmt_ns(ns)} | {ns / max(n, 1) / 1000:.1f} us |")
        lk = sorted(cnt["locks"].items(), key=lambda kv: -kv[1][1])
        if lk:
            lines += ["", "| Contended lock site | Waits | Wait time |", "|---|---:|---:|"]
            lines += [f"| {k} | {n} | {fmt_ns(ns)} |" for k, (n, ns) in lk[:12]]
    return "\n".join(lines) + "\n"


IOCTL_NAMES = {0x5401: "TCGETS", 0x5402: "TCSETS", 0x5403: "TCSETSW", 0x5404: "TCSETSF", 0x540b: "TCFLSH",
               0x540e: "TIOCSCTTY", 0x540f: "TIOCGPGRP", 0x5410: "TIOCSPGRP", 0x5413: "TIOCGWINSZ",
               0x5414: "TIOCSWINSZ", 0x541b: "FIONREAD", 0x5421: "FIONBIO", 0x5450: "FIONCLEX",
               0x5451: "FIOCLEX", 0x5452: "FIOASYNC", 0x80045430: "TIOCGPTN", 0x40045431: "TIOCSPTLCK",
               0x5429: "TIOCGSID", 0x540c: "TIOCEXCL", 0x5437: "TIOCVHANGUP", 0x80081272: "BLKGETSIZE64",
               0x40086602: "FS_IOC_SETFLAGS", 0x80086601: "FS_IOC_GETFLAGS", 0x9408: "BTRFS_IOC_CLONE",
               0x4004940c: "FICLONE", 0x8008700f: "TIOCGPTPEER?"}


def write_census(out, summary, names):
    """Unimplemented calls, failed ioctls and instruction traps per workload."""
    rows = collections.defaultdict(lambda: [0, set(), set()])
    for wid, s in summary.items():
        for kind, code, comm, count in (s["counters"] or {}).get("census", []):
            r = rows[(kind, code)]
            r[0] += count
            r[1].add(comm)
            r[2].add(wid)
    lines = ["| Kind | Name | Code | Count | Programs | Workloads |", "|---|---|---|---:|---|---|"]
    tsv = ["kind\tname\tcode\tcount\tprograms\tworkloads"]
    for (kind, code), (count, comms, wids) in sorted(rows.items(), key=lambda kv: (kv[0][0], -kv[1][0])):
        num = int(code, 16)
        if kind == "syscall":
            name = names.get(num, "?")
        elif kind == "ioctl":
            name = IOCTL_NAMES.get(num, f"dir={num >> 30} type={chr((num >> 8) & 0xff) if 32 <= (num >> 8) & 0xff < 127 else '?'} nr={num & 0xff}")
        else:
            name = "instruction"
        lines.append(f"| {kind} | {name} | {code} | {count} | {', '.join(sorted(comms))} | {', '.join(sorted(wids))} |")
        tsv.append("\t".join([kind, name, code, str(count), ",".join(sorted(comms)), ",".join(sorted(wids))]))
    with open(os.path.join(out, "census.md"), "w") as f:
        f.write("# Census: unimplemented calls, failed ioctls, instruction traps\n\n"
                "From the counters build: system calls that returned ENOSYS, ioctls that returned ENOTTY or "
                "EINVAL (with the request number) and undefined-instruction traps, by guest program.\n\n" +
                "\n".join(lines) + "\n")
    with open(os.path.join(out, "census.tsv"), "w") as f:
        f.write("\n".join(tsv) + "\n")


def block_cache_table(summary):
    """Block-cache wipes, misses and asbestos->lock waits per workload (counters build)."""
    cols = ["wall s", "threads", "gen bumps", "gen wipes", "map wipes", "misses", "found unlocked", "found locked", "compiled",
            "miss to block", "asbestos.c lock waits", "jetsam freed", "retired peak KiB (code)", "batches",
            "free trylock failed", "backlog peak KiB"]
    lines = ["### Block cache and translation lock", "", "| Workload | " + " | ".join(cols) + " |",
             "|---|" + "---:|" * len(cols)]
    for wid, s in summary.items():
        cnt = s["counters"]
        if not cnt or not cnt["files"]:
            continue
        c = cnt["counters"]
        waits = [(k, v) for k, v in cnt["locks"].items() if "asbestos/asbestos.c" in k]
        wait_n = sum(v[0] for _, v in waits)
        wait_ns = sum(v[1] for _, v in waits)
        cells = [str(s["runs"].get("counters", {}).get("wall_s")), str(c.get("dispatch_threads", "-")),
                 str(c.get("invalidate_gen_bumps", 0)), str(c.get("cache_reset_gen", 0)),
                 str(c.get("cache_reset_mem_changes", 0)), str(c.get("cache_miss", "-")),
                 str(c.get("cache_miss_unlocked", "-")), str(c.get("cache_miss_found", "-")), str(c.get("block_compile", 0)),
                 fmt_ns(c.get("cache_miss_lookup_ns", 0)), f"{wait_n} / {fmt_ns(wait_ns)}",
                 str(c.get("jetsam_freed", 0)),
                 f"{c.get('jetsam_peak_bytes', 0) // 1024} ({c.get('jetsam_peak_code_bytes', 0) // 1024})",
                 str(c.get("jetsam_batches", "-")), str(c.get("jetsam_trylock_failed", "-")),
                 str(c.get("jetsam_peak_backlog_bytes", 0) // 1024)]
        lines.append(f"| {wid} | " + " | ".join(cells) + " |")
        for k, (n, ns) in sorted(waits, key=lambda kv: -kv[1][1]):
            lines.append(f"| &nbsp; {k} | " + " | ".join([""] * 10) + f" | {n} / {fmt_ns(ns)} | | | | | |")
    lines += ["", "Times are summed over threads. gen wipes = whole block and return caches dropped because "
              "invalidate_gen moved; map wipes = the same after a page-table change; found = misses whose block "
              "was already translated (without or under asbestos->lock); miss to block includes compile time; "
              "retired peak = most bytes of retired blocks waiting in one address space (gadget code part)."]
    return "\n".join(lines) + "\n"


def cmd_analyze(args):
    out = os.path.abspath(args.out)
    with open(os.path.join(out, "results.json")) as f:
        results = json.load(f)
    binary_name = os.path.basename(args.binary)
    sym2src, gadget_objs = load_symbols(args.build_dir)
    klass, owner, family = classify_instructions(gadget_objs)
    names = syscall_names(args.source)
    print(f"symbols {len(sym2src)}, gadget objects {len(gadget_objs)}, classified instructions {len(klass)}",
          flush=True)
    summary = {}
    md_all = []
    for wid, *_ in WORKLOADS:
        if wid not in results:
            continue
        res = results[wid]
        data = os.path.join(out, f"{wid}.perf.data")
        prof = None
        if os.path.exists(data):
            start = time.monotonic()
            prof = analyze_workload(data, binary_name, sym2src, klass, owner, family)
            print(f"{wid}: {prof['samples']} samples in {time.monotonic() - start:.0f}s", flush=True)
        cnt = load_counters(out, wid)
        summary[wid] = {"runs": res, "profile": prof, "counters": cnt}
        text = report_md(wid, res, prof, cnt, names)
        with open(os.path.join(out, f"{wid}.md"), "w") as f:
            f.write(text)
        md_all.append(text)
    with open(os.path.join(out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=1, default=str)
    write_census(out, summary, names)
    with open(os.path.join(out, "report.md"), "w") as f:
        f.write("# Interpreter profile\n\n" + "\n".join(md_all))
    # Compact summary for the job page.
    keys = ["interpreter dispatch", "block/TLB cache clears", "gadget compute", "guest register file", "guest flags (NZCV)",
            "memory access and TLB", "translation and invalidation", "syscall emulation",
            "locking and atomics", "host kernel (syscall work)", "allocator", "other"]
    short = ["disp", "clear", "comp", "regs", "flags", "mem", "xlate", "sys", "lock", "kern", "alloc", "other"]
    lines = ["| Workload | Guest s (perf) | Guest s (counters) | Native s | Ratio | " + " | ".join(short) +
             " | Top symbol |", "|---|---:|---:|---:|---:|" + "---:|" * len(short) + "---|"]
    for wid, s in summary.items():
        runs = s["runs"]
        g = runs.get("perf", {})
        cr = runs.get("counters", {})
        n = runs.get("native", {})
        gw = g.get("wall_s")
        nw = n.get("wall_s")
        ratio = f"{gw / nw:.0f}x" if gw and nw and g.get("ok") and n.get("ok") else "-"
        gws = f"{gw}" + ("" if g.get("ok") else " FAIL")
        prof = s["profile"]
        cells = [f"{prof['split_pct'].get(k, 0):.0f}" for k in keys] if prof else ["-"] * len(keys)
        top = f"`{prof['top_symbols'][0][0].split(' [')[0]}` {prof['top_symbols'][0][1]:.0f}%" \
            if prof and prof["top_symbols"] else "-"
        crs = f"{cr.get('wall_s')}" + ("" if cr.get("ok", True) else " FAIL")
        lines.append(f"| {wid} | {gws} | {crs} | {nw} | {ratio} | " + " | ".join(cells) + f" | {top} |")
    legend = ("Columns are % of on-CPU samples of the host `ish` process: disp = gadget entry and "
              "next-gadget dispatch plus the C dispatcher and chaining; clear = memsets of the block, return and TLB caches after invalidations or mapping changes; comp = other gadget instructions; regs = "
              "guest register loads/stores in cpu_state; flags = NZCV save/restore; mem = TLB lookup, miss "
              "handling and host page faults under gadgets; xlate = decoding and invalidation; sys = syscall "
              "emulation; lock = mutexes, rwlocks and atomics; kern = other host kernel time.")
    with open(os.path.join(out, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n\n" + legend + "\n\n" + block_cache_table(summary))
    print("\n".join(lines))
    print(block_cache_table(summary))


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--ish-prof")
    r.add_argument("--ish-count")
    r.add_argument("--fakefs", required=True)
    r.add_argument("--native")
    r.add_argument("--out", required=True)
    r.add_argument("--event", default="cpu-clock")
    r.add_argument("--freq", type=int, default=499)
    r.add_argument("--only")
    c = sub.add_parser("ab")
    c.add_argument("--a", required=True)
    c.add_argument("--b", required=True)
    c.add_argument("--a-label", default="A")
    c.add_argument("--b-label", default="B")
    c.add_argument("--fakefs", required=True)
    c.add_argument("--out", required=True)
    c.add_argument("--reps", type=int, default=5)
    c.add_argument("--only")
    b = sub.add_parser("blockprof")
    b.add_argument("--ish", required=True)
    b.add_argument("--fakefs", required=True)
    b.add_argument("--out", required=True)
    b.add_argument("--timeout", type=int, default=900)
    b.add_argument("--only")
    rp = sub.add_parser("reps")
    rp.add_argument("--ish", required=True)
    rp.add_argument("--label", default="ish")
    rp.add_argument("--fakefs", required=True)
    rp.add_argument("--out", required=True)
    rp.add_argument("--reps", type=int, default=3)
    rp.add_argument("--only", required=True)
    m = sub.add_parser("multi")
    m.add_argument("--fakefs", required=True)
    m.add_argument("--out", required=True)
    m.add_argument("--reps", type=int, default=2)
    m.add_argument("--only", required=True)
    m.add_argument("bins", nargs="+", help="label=path")
    cs = sub.add_parser("census")
    cs.add_argument("--ish", required=True)
    cs.add_argument("--fakefs", required=True)
    cs.add_argument("--out", required=True)
    cs.add_argument("--reps", type=int, default=3)
    cs.add_argument("--only", required=True)
    ea = sub.add_parser("envab")
    ea.add_argument("--ish", required=True)
    ea.add_argument("--fakefs", required=True)
    ea.add_argument("--out", required=True)
    ea.add_argument("--reps", type=int, default=3)
    ea.add_argument("--only", required=True)
    ea.add_argument("--env-a", required=True)
    ea.add_argument("--env-b", required=True)
    a = sub.add_parser("analyze")
    a.add_argument("--out", required=True)
    a.add_argument("--build-dir", required=True)
    a.add_argument("--binary", required=True)
    a.add_argument("--source", required=True)
    args = ap.parse_args()
    {"run": cmd_run, "ab": cmd_ab, "blockprof": cmd_blockprof, "reps": cmd_reps, "multi": cmd_multi,
     "analyze": cmd_analyze, "census": cmd_census, "envab": cmd_envab}[args.cmd](args)


if __name__ == "__main__":
    main()
