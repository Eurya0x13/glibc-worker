#!/usr/bin/env python3
"""Build and measure the cooperative execution boundary without a running JVM."""

import argparse
import csv
import io
import json
import math
import os
import shlex
import shutil
import statistics
import subprocess
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
ROOT = PROJECT.parent
CORE = ROOT / "core"


def build(args, executable):
    command = [args.cc] if Path(args.cc).is_file() else shlex.split(args.cc)
    macros = subprocess.check_output(
        [*command, "-dM", "-E", "-"], input="", text=True
    )
    borrowed = (
        "#define __ANDROID__ " in macros and "#define __aarch64__ " in macros
    )
    domain = CORE / "src/domain"
    sources = [HERE / "cost.c", domain / "switch.S", domain / "start.S"]
    if borrowed:
        sources.extend(
            [
                domain / "borrowed-platform.c",
                domain / "borrowed-platform-entry.S",
            ]
        )

    includes = [
        PROJECT / "src/common",
        CORE / "include",
        domain,
        ROOT / "bionic-dlopen/include",
        args.jni_headers,
    ]
    if (args.jni_headers / "linux").is_dir():
        includes.append(args.jni_headers / "linux")

    subprocess.run(
        [
            *command,
            "-std=gnu17",
            "-O3",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-UNDEBUG",
            "-pthread",
            *(["-DGW_RPC_PROFILE=1"] if args.profile_events else []),
            *("-I" + str(path) for path in includes),
            *map(str, sources),
            "-o",
            str(executable),
        ],
        check=True,
    )


def summary(rows):
    output = []
    for mode in dict.fromkeys(row["mode"] for row in rows):
        samples = [row for row in rows if row["mode"] == mode]
        times = sorted(
            int(row["wall_ns"]) / int(row["iterations"]) for row in samples
        )
        operations = sum(int(row["iterations"]) for row in samples)
        wall_ns = sum(int(row["wall_ns"]) for row in samples)
        output.append(
            {
                "mode": mode,
                "batches": len(samples),
                "mean_wall_ns_per_call": wall_ns / operations,
                "median_batch_ns_per_call": statistics.median(times),
                "p95_batch_ns_per_call": times[
                    math.ceil(len(times) * 0.95) - 1
                ],
                "p99_batch_ns_per_call": times[
                    math.ceil(len(times) * 0.99) - 1
                ],
                "calls_per_second": operations * 1e9 / wall_ns,
                "mean_caller_cpu_ns_per_call": sum(
                    int(row["caller_cpu_ns"]) for row in samples
                )
                / operations,
                "caller_voluntary_switches": sum(
                    int(row["voluntary"]) for row in samples
                ),
                "caller_involuntary_switches": sum(
                    int(row["involuntary"]) for row in samples
                ),
            }
        )

    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--jni-headers", type=Path)
    parser.add_argument("--device", help="ADB serial for an Android build")
    parser.add_argument(
        "--cpu-mask", help="Optional hexadecimal taskset mask for the benchmark"
    )
    parser.add_argument("--batches", type=int, default=40)
    parser.add_argument("--iterations", type=int, default=10000)
    parser.add_argument("--mode", default="all")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--profile-events", action="store_true")
    parser.add_argument(
        "--out", type=Path, default=PROJECT / "build/domain-cost"
    )
    args = parser.parse_args()
    if args.jni_headers is None:
        javac = shutil.which("javac")
        if javac:
            args.jni_headers = Path(javac).resolve().parents[1] / "include"
        else:
            parser.error(
                "Pass --jni-headers with the directory containing jni.h"
            )

    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    executable = args.out / "domain-cost"
    build(args, executable)
    test_args = [args.mode, str(args.batches), str(args.iterations)]
    affinity = ["taskset", args.cpu_mask] if args.cpu_mask else []
    if args.device:
        adb = ["adb", "-s", args.device]
        remote = "/data/local/tmp/gw-domain-cost-" + uuid.uuid4().hex
        try:
            subprocess.run([*adb, "push", executable, remote], check=True)
            result = subprocess.check_output(
                [*adb, "shell", shlex.join([*affinity, remote, *test_args])],
                text=True,
                timeout=args.timeout,
            )
        finally:
            subprocess.run([*adb, "shell", "rm", "-f", remote], check=True)
    else:
        result = subprocess.check_output(
            [*affinity, executable, *test_args], text=True, timeout=args.timeout
        )

    rows = list(csv.DictReader(io.StringIO(result)))
    if not rows or any(
        int(row["iterations"]) != args.iterations for row in rows
    ):
        raise RuntimeError("Benchmark did not return complete samples")

    (args.out / "samples.csv").write_text(result)
    summaries = summary(rows)
    if any(row["batches"] != args.batches for row in summaries):
        raise RuntimeError("Benchmark did not return all requested batches")
    report = json.dumps(summaries, indent=2)
    (args.out / "summary.json").write_text(report + "\n")
    print(report)


if __name__ == "__main__":
    main()
