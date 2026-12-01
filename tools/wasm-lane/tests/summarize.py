#!/usr/bin/env python3
"""Combine the per-runner JSON reports into one table of ratios.

  summarize.py DIR   (reads every *.json under DIR written by run_tests.py,
                      bench.py and guest_bench.sh; prints Markdown)

Ratios are taken against Node with its JIT on the same machine, so runners of
different speeds can be compared.
"""
import json
import os
import sys


def load(root):
    tests, benches, guests = [], [], []
    for dirpath, _, files in os.walk(root):
        for name in sorted(files):
            if not name.endswith(".json"):
                continue
            with open(os.path.join(dirpath, name)) as f:
                data = json.load(f)
            if "results" in data:
                tests.append((name, data))
            elif "node_jit" in data:
                benches.append((name, data))
            elif "runs" in data and "guest_node_flags" in data:
                guests.append((name, data))
    return tests, benches, guests


def main():
    tests, benches, guests = load(sys.argv[1])
    out = ["## JIT lane: equivalence tests", "", "| Engine | Passed | Failed |", "|---|---:|---:|"]
    for name, t in tests:
        engine = t["engine"]
        label = "%s (%s)%s" % (engine.get("kind"), engine.get("browser"), "" if engine.get("csp_header", True) else ", no CSP header")
        out.append("| %s | %d | %d |" % (label, t["passed"], t["failed"]))
        for r in t["results"]:
            if not r["ok"]:
                out.append("| &nbsp;&nbsp;failed: %s | | |" % r["name"])
    out += ["", "## JIT lane: mid-sized type-check, ratio to Node JIT on the same machine", "",
            "| Machine | Node JIT ms | --jitless | tsgo native | Lane cold | Lane warm | Lane, one file changed | Guest tsc 6 | Guest tsgo |",
            "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    guest_by_machine = {}
    for name, g in guests:
        guest_by_machine["aarch64"] = g
    for name, b in benches:
        base = b["node_jit"]["median_ms"]
        ratio = lambda ms: "%.2f" % (ms / base) if ms else ""
        lane = b.get("lane_tsc") or {}
        g = guest_by_machine.get(b["machine"]) if b["machine"] == "aarch64" else None
        guest_tsc = g["runs"]["guest_tsc6_node"]["ms"] if g else None
        guest_tsgo = g["runs"]["guest_tsgo"]["ms"] if g else None
        engine = (b.get("engine") or {}).get("browser", "")
        out.append("| %s %s | %.0f | %s | %s | %s | %s | %s | %s | %s |" % (
            b["label"], ("(" + engine + ")") if engine else "", base, ratio(b["node_jitless"]["median_ms"]),
            ratio((b.get("tsgo") or {}).get("median_ms")), ratio((lane.get("cold") or {}).get("total_ms")),
            ratio((lane.get("warm") or {}).get("total_ms")), ratio((lane.get("one_file_changed") or {}).get("total_ms")),
            ratio(guest_tsc), ratio(guest_tsgo)))
    print("\n".join(out))


if __name__ == "__main__":
    main()
