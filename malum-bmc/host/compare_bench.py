#!/usr/bin/env python3
"""Evaluate paired, randomized baseline/candidate runs without hiding uncertainty."""
import argparse
import json
import math
import random
import statistics
from pathlib import Path

# Positive percentage is always a regression. Thresholds are predeclared
# experiment defaults, not claims about measured hardware performance.
METRICS = {
    "throughput_mb_s": ("higher", 1.0),
    "p50_us": ("lower", 2.0),
    "p99_us": ("lower", 3.0),
    "p999_us": ("lower", 5.0),
}
MIN_PAIRS = 20
MIN_OPS = 100000


def compare(rows, seed=346, nboot=10000):
    if len(rows) < MIN_PAIRS:
        raise ValueError(f"need at least {MIN_PAIRS} complete pairs")
    ids = set()
    control = rows[0]["control"]
    if not isinstance(control, dict) or not all(control.get(k) for k in (
            "kernel_sha256", "ssd", "workload", "clock_config", "benchmark_sha256")):
        raise ValueError("missing controlled experiment identity")
    values = {key: [] for key in METRICS}
    first = {"AB": 0, "BA": 0}
    candidate = rows[0]["candidate_mode"]
    if candidate not in ("wired_disabled", "monitor_on", "trace_capture"):
        raise ValueError("invalid candidate mode")
    for row in rows:
        if row["pair"] in ids or row["control"] != control or row["candidate_mode"] != candidate:
            raise ValueError("duplicate pair or mismatched experiment controls")
        ids.add(row["pair"])
        first[row["order"]] += 1
        a, b = row["baseline"], row["candidate"]
        for run in (a, b):
            if (type(run["ops"]) is not int or run["ops"] < MIN_OPS or run["errors"] != 0
                    or run["throttled"] is not False):
                raise ValueError("insufficient operations, errors or throttling")
            if not math.isfinite(run["temp_start_c"]) or not math.isfinite(run["temp_end_c"]):
                raise ValueError("temperature missing")
        if abs(a["temp_start_c"] - b["temp_start_c"]) > 3 or abs(a["temp_end_c"] - b["temp_end_c"]) > 3:
            raise ValueError("temperature mismatch >3 C")
        for key, (direction, _) in METRICS.items():
            x, y = a[key], b[key]
            if not (math.isfinite(x) and math.isfinite(y) and x > 0 and y > 0):
                raise ValueError(f"invalid measurement: {key}")
            values[key].append(100 * ((1 - y / x) if direction == "higher" else (y / x - 1)))
    if min(first.values()) < len(rows) // 3:
        raise ValueError("unbalanced baseline/candidate ordering")
    rng = random.Random(seed)
    report = {}
    # Bonferroni upper percentile across all metrics; conservative nominal
    # family-wise 95% one-sided bootstrap bound on the median paired change.
    percentile = 1 - 0.05 / len(METRICS)
    for key, deltas in values.items():
        resamples = sorted(statistics.median(rng.choices(deltas, k=len(deltas))) for _ in range(nboot))
        upper = resamples[min(nboot - 1, math.ceil(percentile * nboot) - 1)]
        limit = METRICS[key][1]
        report[key] = {"median_regression_pct": statistics.median(deltas),
                       "upper_bound_pct": upper, "margin_pct": limit, "within_margin": upper <= limit}
    return {"ok": all(v["within_margin"] for v in report.values()), "pairs": len(rows), "order": first,
            "candidate_mode": candidate, "control": control, "metrics": report,
            "method": "paired median, one-sided Bonferroni percentile bootstrap", "seed": seed,
            "resamples": nboot}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="JSON Lines, one complete pair per line")
    args = parser.parse_args()
    try:
        with args.input.open(encoding="utf-8") as source:
            result = compare([json.loads(line) for line in source if line.strip()])
    except (ValueError, OSError, KeyError, TypeError) as exc:
        result = {"ok": False, "error": str(exc)}
    print(json.dumps(result, indent=2))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
