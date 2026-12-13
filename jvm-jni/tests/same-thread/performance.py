"""Analyze archived bionic JNI and same-thread JNI benchmark pairs."""

import math
import statistics

CASES = [
    "scalar",
    "callback",
    "nested4",
    "array128",
    "array65536",
    "compute10000",
]


def quantile(values, fraction):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


def analyze(runs):
    summary = []
    for threads in sorted({run["threads"] for run in runs}):
        for case in CASES:
            pairs = []
            for pair in sorted(
                {r["pair"] for r in runs if r["threads"] == threads}
            ):
                group = {
                    r["backend"]: r["cases"][case]
                    for r in runs
                    if r["threads"] == threads and r["pair"] == pair
                }
                if "direct" not in group or "domain" not in group:
                    continue
                direct, domain = group["direct"], group["domain"]
                pairs.append(
                    {
                        "pair": pair,
                        **{
                            key: {
                                "direct": direct[key],
                                "domain": domain[key],
                                "overhead_pct": 100
                                * (domain[key] / direct[key] - 1),
                            }
                            for key in (
                                "batch_median_ns_per_call",
                                "call_p99_ns",
                                "cpu_ns_per_call",
                                "wall_ns_per_call",
                            )
                        },
                    }
                )
            if not pairs:
                continue
            row = {"threads": threads, "case": case, "pairs": pairs}
            for key in (
                "batch_median_ns_per_call",
                "call_p99_ns",
                "cpu_ns_per_call",
                "wall_ns_per_call",
            ):
                row[key] = {
                    "direct": statistics.median(
                        p[key]["direct"] for p in pairs
                    ),
                    "domain": statistics.median(
                        p[key]["domain"] for p in pairs
                    ),
                    "paired_median_overhead_pct": statistics.median(
                        p[key]["overhead_pct"] for p in pairs
                    ),
                    "domain_lower_pairs": sum(
                        p[key]["domain"] < p[key]["direct"] for p in pairs
                    ),
                }
            summary.append(row)
    return summary
