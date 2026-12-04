"""Measure fresh-process native HotSpot bionic JNI and same-thread JNI pairs in one installed APK."""

import argparse
import datetime
import gzip
import hashlib
import json
import math
import shlex
import statistics
import subprocess
import time
from pathlib import Path

from app_uid import installed_paths, run_fixture

CASES = [
    "scalar",
    "callback",
    "nested4",
    "array128",
    "array65536",
    "compute10000",
]
ROOT = Path(__file__).resolve().parents[3]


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--pairs", type=int, default=10)
    parser.add_argument(
        "--threads", type=int, nargs="+", choices=[1, 8], default=[1, 8]
    )
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("pairs must be positive")
    manifest = json.loads((args.build / "manifest.json").read_text())
    for name, digest in manifest["sha256"].items():
        if hashlib.sha256(Path(name).read_bytes()).hexdigest() != digest:
            parser.error(f"Changed build input: {name}")
    if not manifest.get("signal_bootstrap") or not manifest.get("system_load"):
        parser.error("Requires the Android System.load bootstrap build")
    stamp = datetime.datetime.now(datetime.UTC).strftime("%Y%m%dT%H%M%S%fZ")
    output = args.build / "performance" / stamp
    output.mkdir(parents=True)
    apk = (
        ROOT
        / "jvm-jni/build/tests/same-thread"
        / f"smoke-{manifest['abi']}.apk"
    )
    metadata = {
        "native": manifest,
        "apk_sha256": hashlib.sha256(apk.read_bytes()).hexdigest(),
        "runner_sha256": hashlib.sha256(
            Path(__file__).read_bytes()
        ).hexdigest(),
        "pairs": args.pairs,
        "threads": args.threads,
        "serial": args.serial,
        "scope": "app-UID native HotSpot; System.load JNI; no CheckJNI/JFR/forced GC in timed windows",
    }
    (output / "manifest.json").write_text(json.dumps(metadata, indent=2) + "\n")
    adb = ["adb", "-s", args.serial]

    def shell(*arguments, check=True):
        return subprocess.run(
            [*adb, "shell", shlex.join(arguments)],
            capture_output=True,
            text=True,
            timeout=30,
            check=check,
        ).stdout

    native_dir, _ = installed_paths(adb, apk, manifest["abi"])
    (output / "device.txt").write_text(shell("getprop"))
    runs = []
    print(output, flush=True)

    def run(backend, threads, pair):
        label = f"t{threads}-p{pair:02d}-{backend}"
        before = shell("dumpsys", "battery") + shell(
            "dumpsys", "thermalservice"
        )
        raw_log = output / (label + ".txt")
        uid, exit_status = run_fixture(
            adb,
            apk,
            native_dir,
            manifest["jre_artifact"],
            "smoke",
            180,
            raw_log,
            benchmark=backend,
            threads=threads,
        )
        report = raw_log.read_text(errors="replace")
        raw_log.unlink()
        with gzip.open(output / (label + ".txt.gz"), "wt") as file:
            file.write(report)
        (output / (label + "-device.txt")).write_text(
            before
            + "\nAFTER\n"
            + shell("dumpsys", "battery")
            + shell("dumpsys", "thermalservice")
        )

        def rows(marker):
            return [
                json.loads(line[len(marker) + 1 :])
                for line in report.splitlines()
                if line.startswith(marker + " ")
            ]

        result = rows("SYSTEM_BENCH_RESULT")
        life = rows("SYSTEM_LOAD_LIFECYCLE")
        bootstrap = rows("NATIVE_BOOTSTRAP")
        samples, resources = (
            rows("SYSTEM_BENCH_SAMPLES"),
            rows("SYSTEM_BENCH_RESOURCE"),
        )
        expected_loads = 0 if backend == "direct" else 1
        if (
            exit_status != 0
            or result
            != [
                {
                    "result": "PASS",
                    "direct": backend == "direct",
                    "loads": expected_loads,
                    "unloads": expected_loads,
                }
            ]
            or len(life) != 1
            or not life[0]["vm_destroyed"]
            or (life[0]["domains_created"] > 0) != (backend == "domain")
            or [row["stage"] for row in bootstrap]
            != ["before-vm", "after-vm", "after-guest-jni"]
            or any(
                row["uid"] != uid
                or row["art_loaded"]
                or not row["router_verified"]
                for row in bootstrap
            )
            or any(
                marker in report
                for marker in (
                    "WARNING in native method",
                    "handler modified",
                    "NATIVE_SIGNAL_PRESSURE",
                    "Exception in thread",
                )
            )
            or len(samples) != threads * len(CASES)
            or len(resources) != len(CASES)
            or {(s["thread"], s["case"]) for s in samples}
            != {(t, c) for t in range(threads) for c in CASES}
            or {r["case"] for r in resources} != set(CASES)
        ):
            raise SystemExit(f"Invalid benchmark/lifecycle: {label}; {output}")
        cases = {}
        for case in CASES:
            selection = [s for s in samples if s["case"] == case]
            iterations = 64 if case == "array65536" else 256
            if any(
                s["iterations"] != iterations
                or s["warmup_batches"] != 8
                or len(s["batch_ns"]) != 30
                or len(s["call_ns"]) != 512
                or any(n <= 0 for n in s["batch_ns"] + s["call_ns"])
                for s in selection
            ):
                raise SystemExit("Incomplete timing samples")
            resource = next(r for r in resources if r["case"] == case)
            count = iterations * 30 * threads
            if resource["calls"] != count or resource["cpu_ns"] <= 0:
                raise SystemExit("Invalid CPU accounting")
            cases[case] = {
                "batch_median_ns_per_call": statistics.median(
                    n / iterations for s in selection for n in s["batch_ns"]
                ),
                "call_p50_ns": quantile(
                    [n for s in selection for n in s["call_ns"]], 0.50
                ),
                "call_p99_ns": quantile(
                    [n for s in selection for n in s["call_ns"]], 0.99
                ),
                "cpu_ns_per_call": resource["cpu_ns"] / count,
                "wall_ns_per_call": resource["wall_ns"] / count,
                "voluntary_per_call": resource["voluntary"] / count,
                "involuntary_per_call": resource["involuntary"] / count,
            }
        runs.append(
            {
                "backend": backend,
                "threads": threads,
                "pair": pair,
                "cases": cases,
                "lifecycle": life[0],
                "exit_status": exit_status,
            }
        )
        (output / "summary.json").write_text(
            json.dumps({"runs": runs, "comparisons": analyze(runs)}, indent=2)
            + "\n"
        )
        print(label, "PASS", flush=True)
        time.sleep(2)

    for threads in args.threads:
        for pair in range(1, args.pairs + 1):
            for backend in (
                ["direct", "domain"] if pair % 2 else ["domain", "direct"]
            ):
                run(backend, threads, pair)
    print("COMPLETE", output, flush=True)


if __name__ == "__main__":
    main()
