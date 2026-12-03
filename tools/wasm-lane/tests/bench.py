#!/usr/bin/env python3
"""Time the mid-sized fixture: native Node (JIT), Node --jitless, the native
TypeScript 7 binary when present, and the JIT lane in a browser (cold, warm,
one file changed); esbuild under Node and in the lane; and the cost of
shipping file sets of several sizes into the lane.

  bench.py [--browser chromium|safari|chrome-webdriver|none] [--runs 3] [--json FILE] [--markdown FILE]
"""
import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "host"))
from paths import LANE, BUNDLE, FRONT_END, VENDOR  # noqa: E402
sys.path.insert(0, HERE)

import termios_jit  # noqa: E402
import gen_midsize  # noqa: E402

TSC = os.path.join(VENDOR, "typescript", "lib", "tsc.js")
ESBUILD = os.path.join(VENDOR, "esbuild-wasm", "bin", "esbuild")
NODE = os.environ.get("NODE", shutil.which("node") or "node")
TSC_ARGS = ["--noEmit", "-p", "."]
ESBUILD_ARGS = ["src/main.ts", "--bundle", "--platform=node", "--outfile=dist/main.js", "--log-level=warning"]


def make_project(work):
    project = os.path.join(work, "midsize")
    gen_midsize.generate(project, 40)
    types = os.path.join(project, "node_modules", "@types")
    os.makedirs(types)
    shutil.copytree(os.path.join(VENDOR, "types-node"), os.path.join(types, "node"))
    shutil.copytree(os.path.join(VENDOR, "undici-types"), os.path.join(project, "node_modules", "undici-types"))
    return project


def timed(argv, cwd, runs):
    times, out = [], None
    for _ in range(runs):
        t0 = time.perf_counter()
        p = subprocess.run(argv, cwd=cwd, capture_output=True, text=True)
        times.append((time.perf_counter() - t0) * 1000)
        out = p
    return {"median_ms": statistics.median(times), "runs_ms": [round(t) for t in times],
            "exit_code": out.returncode, "lines": out.stdout.count("\n")}


def tsgo_binary():
    arch = {"x86_64": "x64", "aarch64": "arm64", "arm64": "arm64"}.get(platform.machine())
    path = os.path.join(VENDOR, "tsgo-linux-%s" % arch, "lib", "tsc")
    if sys.platform != "linux" or not arch or not os.path.exists(path):
        return None
    copy = os.path.join(tempfile.mkdtemp(prefix="tsgo-"), "tsc")
    shutil.copy(path, copy)
    os.chmod(copy, 0o755)
    for name in os.listdir(os.path.dirname(path)):
        if name.startswith("lib.") and name.endswith(".d.ts"):
            shutil.copy(os.path.join(os.path.dirname(path), name), os.path.dirname(copy))
    return copy


def lane_runs(browser_kind, project, runs, results, max_mb=100):
    import lane_host
    from browsers import open_browser
    server = lane_host.LaneServer()
    browser = open_browser(browser_kind)
    try:
        client = lane_host.LaneClient(browser, server)
        results["engine"] = {"browser": browser.version, "user_agent": client.ready.get("engine")}

        def lane(tool, args):
            t0 = time.perf_counter()
            response, _, _, timing = termios_jit.run_lane(tool, args, project, client.run_pack, False)
            total = (time.perf_counter() - t0) * 1000
            assert response["status"] == "ok", response
            t = response["timing"]
            return {"total_ms": total, "run_ms": t["run_ms"], "tool_load_ms": t.get("tool_load_ms", 0),
                    "page_data_ms": t.get("data_ms", 0), "collect_ms": timing["collect_ms"],
                    "request_bytes": timing["request_bytes"], "exit_code": response["exit_code"]}

        def reset():
            client.post({"t": "stop-workers"})
            client.wait_for({"stats"})
            client.post({"t": "drop-cache"})
            client.wait_for({"stats"})

        for tool, args in (("tsc", TSC_ARGS), ("esbuild", ESBUILD_ARGS)):
            cold = []
            for _ in range(runs):
                reset()
                cold.append(lane(tool, args))
            warm = [lane(tool, args) for _ in range(runs)]
            # One file changed: only its contents travel; the worker stays warm.
            target = os.path.join(project, "src", "domains", "order", "mapper.ts")
            original = open(target).read()
            changed = []
            for i in range(runs):
                with open(target, "w") as f:
                    f.write(original + "\nexport const revision%d = %d;\n" % (i, i))
                changed.append(lane(tool, args))
            with open(target, "w") as f:
                f.write(original)
            results["lane_" + tool] = {
                "cold": summarize(cold), "warm": summarize(warm), "one_file_changed": summarize(changed)}

        # Transfer cost alone: file sets of several sizes, a trivial run.
        transfer = []
        for count, size in ((400, 8000), (2000, 10000), (5000, 20000)):
            if count * size > max_mb * 1e6:
                continue
            folder = os.path.realpath(tempfile.mkdtemp(prefix="lane-ship-"))
            for i in range(count):
                sub = os.path.join(folder, "src", "m%02d" % (i % 50))
                os.makedirs(sub, exist_ok=True)
                with open(os.path.join(sub, "f%05d.ts" % i), "w") as f:
                    line = "export const value%d = %d; // %s\n" % (i, i, "x" * 40)
                    f.write((line * (size // len(line) + 1))[:size])
            fileset, root, options = termios_jit.build_job("tsc", ["--version"], folder)
            request = {"tool": "tsc", "args": ["--version"], "cwd": folder, "files": fileset.files(),
                       "roots": fileset.roots, "options": options}
            row = {"files": count, "mb": round(fileset.supplied / 1e6, 1)}
            for mode in ("inline", "pack"):
                reset()
                header, _ = client.run(request, fileset.blobs, transfer=mode)
                warm_header, _ = client.run(request, fileset.blobs, transfer=mode)
                row[mode] = {"host_ms": header["timing"]["host_need_ms"] + header["timing"]["host_send_ms"],
                             "page_ms": header["timing"]["data_ms"],
                             "cached_host_ms": warm_header["timing"]["host_need_ms"] + warm_header["timing"]["host_send_ms"]}
            transfer.append(row)
            shutil.rmtree(folder)
        results["transfer"] = transfer
    finally:
        browser.close()
        server.close()


def summarize(rows):
    keys = rows[0].keys()
    return {k: (statistics.median(r[k] for r in rows) if isinstance(rows[0][k], (int, float)) else rows[0][k]) for k in keys}


def markdown(r):
    lines = ["## JIT lane timing: %s" % r["label"], "",
             "Mid-sized fixture: %d TypeScript files plus @types/node; `tsc --noEmit -p .`, median of %d runs." % (r["files"], r["runs"]), "",
             "| Run | Wall ms | Ratio to Node JIT |", "|---|---:|---:|"]
    base = r["node_jit"]["median_ms"]

    def row(name, ms):
        lines.append("| %s | %.0f | %.2f |" % (name, ms, ms / base))
    row("Node %s, JIT" % r["node_version"], base)
    row("Node --jitless", r["node_jitless"]["median_ms"])
    if r.get("tsgo"):
        row("TypeScript 7 native binary (tsgo)", r["tsgo"]["median_ms"])
    lane = r.get("lane_tsc")
    if lane:
        for phase in ("cold", "warm", "one_file_changed"):
            row("Lane %s, %s (front end to result)" % (r["engine"]["browser"], phase.replace("_", " ")), lane[phase]["total_ms"])
        lines += ["", "Lane breakdown (ms, median): " + "; ".join(
            "%s: tool load %.0f, page data %.0f, run %.0f, front end collect %.0f, %d request bytes" % (
                phase, lane[phase]["tool_load_ms"], lane[phase]["page_data_ms"], lane[phase]["run_ms"],
                lane[phase]["collect_ms"], lane[phase]["request_bytes"]) for phase in ("cold", "warm", "one_file_changed"))]
    lines += ["", "esbuild bundle of the same project (`%s`):" % " ".join(ESBUILD_ARGS[:3]), "",
              "| Run | Wall ms | Ratio to esbuild-wasm under Node |", "|---|---:|---:|"]
    eb = r["esbuild_node_wasm"]["median_ms"]
    lines.append("| esbuild-wasm under Node (JIT) | %.0f | 1.00 |" % eb)
    if r.get("lane_esbuild"):
        for phase in ("cold", "warm", "one_file_changed"):
            ms = r["lane_esbuild"][phase]["total_ms"]
            lines.append("| Lane, %s | %.0f | %.2f |" % (phase.replace("_", " "), ms, ms / eb))
    if r.get("transfer"):
        lines += ["", "Shipping file sets into the lane (trivial run; host = this test driver, page = decode, hash and cache in the page):", "",
                  "| Files | MB | Inline base64: host ms | page ms | Binary pack: host ms | page ms | Already cached: host ms |",
                  "|---:|---:|---:|---:|---:|---:|---:|"]
        for t in r["transfer"]:
            lines.append("| %d | %.1f | %.0f | %.0f | %.0f | %.0f | %.0f |" % (
                t["files"], t["mb"], t["inline"]["host_ms"], t["inline"]["page_ms"], t["pack"]["host_ms"],
                t["pack"]["page_ms"], t["pack"]["cached_host_ms"]))
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--browser", default="chromium")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--label", default=platform.platform())
    parser.add_argument("--transfer-max-mb", type=int, default=100)
    parser.add_argument("--json")
    parser.add_argument("--markdown")
    args = parser.parse_args()
    work = os.path.realpath(tempfile.mkdtemp(prefix="lane-bench-"))
    os.environ["XDG_CACHE_HOME"] = os.path.join(work, "cache")
    project = make_project(work)
    r = {"label": args.label, "runs": args.runs, "machine": platform.machine(),
         "node_version": subprocess.run([NODE, "--version"], capture_output=True, text=True).stdout.strip(),
         "files": sum(1 for _, _, fs in os.walk(os.path.join(project, "src")) for f in fs if f.endswith(".ts"))}
    r["node_jit"] = timed([NODE, TSC] + TSC_ARGS, project, args.runs)
    r["node_jitless"] = timed([NODE, "--jitless", TSC] + TSC_ARGS, project, max(1, args.runs))
    tsgo = tsgo_binary()
    if tsgo:
        r["tsgo"] = timed([tsgo] + TSC_ARGS, project, args.runs)
    r["esbuild_node_wasm"] = timed([NODE, ESBUILD] + ESBUILD_ARGS, project, args.runs)
    if args.browser != "none":
        lane_runs(args.browser, project, args.runs, r, args.transfer_max_mb)
    text = markdown(r)
    print(text)
    if args.json:
        os.makedirs(os.path.dirname(os.path.abspath(args.json)), exist_ok=True)
        with open(args.json, "w") as f:
            json.dump(r, f, indent=1)
    if args.markdown:
        with open(args.markdown, "a") as f:
            f.write(text)
    shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
