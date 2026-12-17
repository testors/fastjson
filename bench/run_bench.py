#!/usr/bin/env python3
"""
Benchmark runner and Markdown report / diff generator for fastjson.
"""

import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from collections import defaultdict


def run_jq_jsonl_baseline(data_dir: str) -> dict:
    """Optional CLI baseline using jq on logs.jsonl (W6 equivalent)."""
    jq_bin = shutil.which("jq")
    jsonl_path = os.path.join(data_dir, "logs.jsonl")
    if not jq_bin or not os.path.exists(jsonl_path):
        return None

    size_bytes = os.path.getsize(jsonl_path)
    cmd = [
        jq_bin,
        "-r",
        'select(.level == "ERROR") | [.ts, .user.id, .req.latency_ms, .msg] | @tsv',
        jsonl_path,
    ]
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    line_count = proc.stdout.count(b"\n")
    mb_s = (size_bytes / 1e6) / (elapsed_ms / 1000.0)
    return {
        "workload": "w6",
        "workload_title": "JSONL 1-Pass Filter+Extract (CLI baseline)",
        "dataset": "logs.jsonl",
        "bytes": size_bytes,
        "adapter": "jq_cli",
        "lang": "C (CLI)",
        "model": "CLI filter",
        "mutates_input": False,
        "iters": 1,
        "min_ms": round(elapsed_ms, 4),
        "median_ms": round(elapsed_ms, 4),
        "p95_ms": round(elapsed_ms, 4),
        "peak_mb_s": round(mb_s, 2),
        "median_mb_s": round(mb_s, 2),
        "count": line_count,
        "hash": "cli-line-count",
        "fsum": 0.0,
        "verified": True,
    }


def render_markdown(report: dict) -> str:
    by_wl = defaultdict(list)
    wl_order = []
    for r in report["results"]:
        wl = r["workload"]
        if wl not in by_wl:
            wl_order.append(wl)
        by_wl[wl].append(r)

    lines = []
    lines.append(f"# fastjson Benchmark Results ({platform.machine()} / {platform.system()})")
    lines.append("")
    lines.append(f"- Dataset directory: `{report['data_dir']}`")
    lines.append("- Throughput unit: decimal **MB/s** (`1000 MB/s = 1.00 GB/s`), based on median and peak (min) latency.")
    lines.append("")

    for wl in wl_order:
        rows = by_wl[wl]
        first = rows[0]
        mb = first["bytes"] / (1024 * 1024)
        lines.append(f"## [{wl}] {first['workload_title']} (`{first['dataset']}`, {mb:.2f} MiB)")
        lines.append("")
        lines.append("| Adapter | Model | Median (ms) | Peak (ms) | Median (MB/s) | Peak (MB/s) | vs Fastest | Checksum |")
        lines.append("| --- | --- | ---: | ---: | ---: | ---: | ---: | :---: |")

        best_med = max(r["median_mb_s"] for r in rows) if rows else 1.0
        for r in sorted(rows, key=lambda x: -x["median_mb_s"]):
            ratio = (r["median_mb_s"] / best_med) if best_med > 0 else 0.0
            chk = "OK" if r["verified"] else "FAIL"
            lines.append(
                f"| `{r['adapter']}` | {r['model']} | {r['median_ms']:.3f} | {r['min_ms']:.3f} | "
                f"{r['median_mb_s']:.1f} | {r['peak_mb_s']:.1f} | {ratio * 100:.1f}% | {chk} |"
            )
        lines.append("")
    return "\n".join(lines)


def compare_reports(base_path: str, cur_path: str) -> None:
    with open(base_path, "r", encoding="utf-8") as f:
        base = json.load(f)
    with open(cur_path, "r", encoding="utf-8") as f:
        cur = json.load(f)

    base_map = {(r["workload"], r["adapter"]): r for r in base["results"]}
    print(f"Comparing {cur_path} vs baseline {base_path}\n")
    print(f"{'WL':<5} {'Adapter':<20} {'Base(MB/s)':>11} {'Cur(MB/s)':>11} {'Delta':>9}")
    print("-" * 62)
    for r in cur["results"]:
        key = (r["workload"], r["adapter"])
        if key not in base_map:
            print(f"{r['workload']:<5} {r['adapter']:<20} {'(new)':>11} {r['median_mb_s']:>11.1f} {'N/A':>9}")
            continue
        b = base_map[key]
        delta_pct = ((r["median_mb_s"] - b["median_mb_s"]) / b["median_mb_s"]) * 100.0 if b["median_mb_s"] > 0 else 0.0
        print(f"{r['workload']:<5} {r['adapter']:<20} {b['median_mb_s']:>11.1f} {r['median_mb_s']:>11.1f} {delta_pct:>+8.1f}%")


def main() -> None:
    parser = argparse.ArgumentParser(description="Run fastjson comparison benchmarks.")
    parser.add_argument("--bin", default="bench/fj_bench", help="Path to compiled benchmark binary")
    parser.add_argument("--data-dir", default="bench/data", help="Dataset directory")
    parser.add_argument("--out-json", default="bench/results/latest.json", help="Output JSON report path")
    parser.add_argument("--out-md", default="bench/results/latest.md", help="Output Markdown report path")
    parser.add_argument("--workload", default="", help="Comma-separated workload filter")
    parser.add_argument("--adapter", default="", help="Comma-separated adapter filter")
    parser.add_argument("--min-iters", type=int, default=5)
    parser.add_argument("--max-iters", type=int, default=40)
    parser.add_argument("--target-sec", type=float, default=0.40)
    parser.add_argument("--with-jq", action="store_true", help="Also run jq CLI baseline on W6 (logs.jsonl)")
    parser.add_argument("--compare", nargs=2, metavar=("BASE_JSON", "CUR_JSON"), help="Compare two JSON result files")
    args = parser.parse_args()

    if args.compare:
        compare_reports(args.compare[0], args.compare[1])
        return

    os.makedirs(os.path.dirname(args.out_json) or ".", exist_ok=True)
    cmd = [
        args.bin,
        "--data-dir", args.data_dir,
        "--json-out", args.out_json,
        "--min-iters", str(args.min_iters),
        "--max-iters", str(args.max_iters),
        "--target-sec", str(args.target_sec),
    ]
    if args.workload:
        cmd += ["--workload", args.workload]
    if args.adapter:
        cmd += ["--adapter", args.adapter]

    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        sys.exit(proc.returncode)

    with open(args.out_json, "r", encoding="utf-8") as f:
        report = json.load(f)

    if args.with_jq and (not args.workload or "w6" in args.workload.split(",")):
        print("\nRunning jq CLI baseline on logs.jsonl (W6)...")
        jq_res = run_jq_jsonl_baseline(args.data_dir)
        if jq_res:
            # Verify matched count against library results if available
            w6_refs = [r["count"] for r in report["results"] if r["workload"] == "w6"]
            if w6_refs:
                jq_res["verified"] = (jq_res["count"] == w6_refs[0])
            report["results"].append(jq_res)
            with open(args.out_json, "w", encoding="utf-8") as f:
                json.dump(report, f, indent=2)
                f.write("\n")
            print(f"  jq_cli: {jq_res['median_ms']:.1f} ms ({jq_res['median_mb_s']:.1f} MB/s), matched={jq_res['count']}")

    md = render_markdown(report)
    os.makedirs(os.path.dirname(args.out_md) or ".", exist_ok=True)
    with open(args.out_md, "w", encoding="utf-8") as f:
        f.write(md)
        f.write("\n")
    print(f"Saved Markdown report -> {args.out_md}")


if __name__ == "__main__":
    main()
