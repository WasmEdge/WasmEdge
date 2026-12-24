#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
"""Run the benchmarks of the collector on a baseline and a head build tree.

The script builds test/gc/bench/GCBench.cpp once against the headers and the
library of each build tree, so the baseline tree needs no change. It runs the
two builds in turn, pinned to fixed cores, and compares the medians. It exits
with 1 if the median of a benchmark of the head is more than 3 percent worse
than the median of the baseline, or a start-up time more than 5 milliseconds
worse.

With --interruptible, both builds compile with the interruptible option, so
the comparison also covers the stop check of compiled code.

The head also gives reports with absolute values only: the retained roots on
two threads, the small workload with cycle requests, the pause report, the
lookup time of the range table, and the pause of a dump with a 1 GiB memory.
The last ones need the wasmedgeGCBench target of the head tree.
"""

import argparse
import json
import os
import pathlib
import platform
import statistics
import subprocess
import sys
import time

SOURCE = pathlib.Path(__file__).resolve().parent / "GCBench.cpp"
TOLERANCE = 0.03
STARTUP_TOLERANCE_MS = 5.0
SCENARIOS = ("warm-workers", "no-worker")
STARTUP_MODES = ("interp", "aot")


def read_cache(tree):
    cache = {}
    path = tree / "CMakeCache.txt"
    if path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in line and ":" in line.split("=", 1)[0] and not line.startswith(("//", "#")):
                key, value = line.split("=", 1)
                cache[key.split(":", 1)[0]] = value
    return cache


def describe(tree):
    cache = read_cache(tree)
    keys = (
        "CMAKE_BUILD_TYPE",
        "CMAKE_CXX_COMPILER",
        "LLVM_DIR",
        "WASMEDGE_USE_LLVM",
        "WASMEDGE_REFHEAP_FORCE_CHUNK_MODE",
        "CMAKE_HOME_DIRECTORY",
    )
    info = {key: cache.get(key, "") for key in keys}
    try:
        info["commit"] = subprocess.run(
            ["git", "-C", info["CMAKE_HOME_DIRECTORY"] or str(tree), "rev-parse", "HEAD"],
            capture_output=True, text=True, check=True,
        ).stdout.strip()
    except (subprocess.CalledProcessError, OSError):
        info["commit"] = ""
    return info


def build_tool(cxx, tree, out, head):
    out.parent.mkdir(parents=True, exist_ok=True)
    lib = (tree / "lib" / "api").resolve()
    cmd = [
        cxx, "-std=c++17", "-O2", "-I", str(tree / "include" / "api"), str(SOURCE),
        "-L", str(lib), "-lwasmedge", f"-Wl,-rpath,{lib}", "-lpthread", "-o", str(out),
    ]
    if head:
        cmd.insert(1, "-DGC_BENCH_HEAD")
    subprocess.run(cmd, check=True)


def parse(text):
    results = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[0] == "result":
            results[parts[1]] = float(parts[2])
    return results


def run_tool(cores, tool, *args, timeout=1800):
    cmd = ["taskset", "-c", cores, str(tool), *map(str, args)]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return proc.returncode, parse(proc.stdout), proc.stdout + proc.stderr


def median(values):
    return statistics.median(values) if values else None


def compare(samples, scenario):
    rows = []
    base = samples["baseline"]
    head = samples["head"]
    for name in sorted(set(base) & set(head)):
        if name.startswith("workers."):
            continue
        b, h = median(base[name]), median(head[name])
        if name.startswith("startup."):
            ok = h - b <= STARTUP_TOLERANCE_MS
            change = h - b
        else:
            ok = h <= b * (1 + TOLERANCE)
            change = (h / b - 1) * 100 if b else float("inf")
        rows.append({
            "scenario": scenario, "name": name, "baseline": b, "head": h,
            "change": change, "unit": "ms" if name.startswith("startup.") else "%",
            "ok": ok, "runs": min(len(base[name]), len(head[name])),
        })
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--baseline", required=True, type=pathlib.Path)
    parser.add_argument("--head", required=True, type=pathlib.Path)
    parser.add_argument("--runs", type=int, default=10)
    parser.add_argument("--out", required=True, type=pathlib.Path)
    parser.add_argument("--cxx", default="clang++")
    parser.add_argument("--cores", default="2", help="cores of the compared runs")
    parser.add_argument("--report-cores", default="2-5", help="cores of the reports")
    parser.add_argument("--modes", default="interp,aot,jit")
    parser.add_argument("--workload-seconds", type=float, default=10.0)
    parser.add_argument("--workload-runs", type=int, default=3)
    parser.add_argument("--skip-reports", action="store_true")
    parser.add_argument("--interruptible", action="store_true",
                        help="compile with the interruptible option in both builds")
    args = parser.parse_args()
    if args.interruptible:
        os.environ["GC_BENCH_INTERRUPTIBLE"] = "1"

    work = args.out.parent / (args.out.stem + "-work")
    trees = {"baseline": args.baseline.resolve(), "head": args.head.resolve()}
    tools = {}
    for label, tree in trees.items():
        tools[label] = work / label / "GCBench"
        build_tool(args.cxx, tree, tools[label], label == "head")
        code, _, text = run_tool(args.cores, tools[label], "prepare", work / label / "files")
        if code != 0:
            sys.exit(f"prepare failed for {label}:\n{text}")

    scenarios = list(SCENARIOS)
    code, _, _ = run_tool(args.cores, tools["head"], "startup", "interp",
                          work / "head" / "files", time.monotonic_ns(), "no-worker")
    if code == 3:
        print("no thread limit on this host: the no-worker scenario is skipped")
        scenarios.remove("no-worker")

    modes = args.modes.split(",")
    samples = {s: {"baseline": {}, "head": {}} for s in scenarios}
    for run in range(args.runs):
        order = ["baseline", "head"] if run % 2 == 0 else ["head", "baseline"]
        for scenario in scenarios:
            extra = ["no-worker"] if scenario == "no-worker" else []
            for label in order:
                files = work / label / "files"
                for mode in modes:
                    code, res, text = run_tool(args.cores, tools[label], "run", mode, files, *extra)
                    if code != 0:
                        sys.exit(f"{label} {mode} {scenario} failed:\n{text}")
                    for name, value in res.items():
                        samples[scenario][label].setdefault(name, []).append(value)
                for mode in STARTUP_MODES:
                    if mode not in modes:
                        continue
                    code, res, text = run_tool(args.cores, tools[label], "startup", mode, files,
                                               time.monotonic_ns(), *extra)
                    if code != 0:
                        sys.exit(f"{label} startup {mode} {scenario} failed:\n{text}")
                    for name, value in res.items():
                        samples[scenario][label].setdefault(name, []).append(value)
        print(f"run {run + 1} of {args.runs} done", flush=True)

    rows = []
    for scenario in scenarios:
        rows += compare(samples[scenario], scenario)

    reports = {}
    if not args.skip_reports:
        for run in range(args.workload_runs):
            for label in (["baseline", "head"] if run % 2 == 0 else ["head", "baseline"]):
                _, res, _ = run_tool(args.report_cores, tools[label], "workload",
                                     work / label / "files", args.workload_seconds, 40000)
                for name, value in res.items():
                    reports.setdefault(f"{label}/{name}", []).append(value)
        _, res, _ = run_tool(args.report_cores, tools["head"], "roots", work / "head" / "files")
        for name, value in res.items():
            reports.setdefault(f"head/{name}", []).append(value)
        built = subprocess.run(["cmake", "--build", str(trees["head"]), "--target", "wasmedgeGCBench"])
        internal = trees["head"] / "test" / "gc" / "bench" / "wasmedgeGCBench"
        if built.returncode == 0 and internal.is_file():
            files = work / "head" / "files"
            for run in range(args.workload_runs):
                _, res, _ = run_tool(args.report_cores, internal, "workload", files,
                                     args.workload_seconds, 40000)
                for name, value in res.items():
                    reports.setdefault(f"head-requests/{name}", []).append(value)
            for cmd in (("pause", files), ("ranges",), ("dump", files)):
                code, res, text = run_tool(args.report_cores, internal, *cmd)
                if code != 0:
                    reports[f"error/{cmd[0]}"] = text[-2000:]
                for name, value in res.items():
                    reports.setdefault(f"head/{name}", []).append(value)
        else:
            reports["error/internal"] = "cannot build wasmedgeGCBench in the head tree"

    governor = pathlib.Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    result = {
        "host": {
            "machine": platform.machine(),
            "kernel": platform.release(),
            "cpu": next((line.split(":", 1)[1].strip()
                         for line in pathlib.Path("/proc/cpuinfo").read_text().splitlines()
                         if line.startswith("model name")), ""),
            "governor": governor.read_text().strip() if governor.is_file() else "",
            "cores": args.cores,
            "report-cores": args.report_cores,
            "interruptible": args.interruptible,
        },
        "builds": {label: describe(tree) for label, tree in trees.items()},
        "runs": args.runs,
        "comparisons": rows,
        "samples": samples,
        "reports": reports,
    }
    args.out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")

    for row in rows:
        mark = "ok" if row["ok"] else "WORSE"
        print(f"{row['scenario']:13} {row['name']:16} {row['baseline']:12.4f} "
              f"{row['head']:12.4f} {row['change']:+8.2f} {row['unit']:2} {mark}")
    for name, values in sorted(reports.items()):
        if isinstance(values, list):
            print(f"report {name} {median(values):.4f}")
        else:
            print(f"report {name}: {values}")
    return 0 if all(row["ok"] for row in rows) else 1


if __name__ == "__main__":
    sys.exit(main())
