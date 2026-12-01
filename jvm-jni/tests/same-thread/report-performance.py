"""Validate a complete paired capture and archive its raw evidence and report."""

import argparse
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path

source = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location(
    "bridge_performance", source / "performance.py"
)
performance = importlib.util.module_from_spec(spec)
spec.loader.exec_module(performance)
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("capture", type=Path)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
capture, output = args.capture.resolve(), args.output.resolve()
manifest = json.loads((capture / "manifest.json").read_text())
summary = json.loads((capture / "summary.json").read_text())
runs = summary["runs"]
expected = {
    (t, p, b)
    for t in manifest["threads"]
    for p in range(1, manifest["pairs"] + 1)
    for b in ("direct", "domain")
}
actual = {(r["threads"], r["pair"], r["backend"]) for r in runs}
if expected != actual or len(runs) != len(expected):
    parser.error("Incomplete capture: do not publish partial A/B as final")
comparisons = performance.analyze(runs)
if comparisons != summary["comparisons"]:
    parser.error("Summary does not reproduce from per-run metrics")
for r in runs:
    path = capture / f"t{r['threads']}-p{r['pair']:02d}-{r['backend']}.txt.gz"
    with gzip.open(path, "rt") as file:
        text = file.read()
    if (
        'SYSTEM_BENCH_RESULT {"result":"PASS"' not in text
        or "APP_DOMAIN_EXIT=0" not in text
    ):
        parser.error(f"Missing successful raw evidence: {path}")

output.mkdir(parents=True, exist_ok=True)
# Keep logs compact and omit unrelated device identifiers from the shareable
# archive. Unfiltered getprop remains only in the ignored local capture.
files = {}
properties = {
    "ro.product.model",
    "ro.product.manufacturer",
    "ro.build.fingerprint",
    "ro.build.version.sdk",
    "ro.product.cpu.abi",
}
for path in capture.iterdir():
    if not path.is_file():
        continue
    if path.suffix == ".gz":
        with gzip.open(path, "rt") as file:
            files[path.stem] = file.read()
    elif path.name == "device.txt":
        files[path.name] = (
            "\n".join(
                line
                for line in path.read_text().splitlines()
                if line.split("]: ", 1)[0].lstrip("[") in properties
            )
            + "\n"
        )
    else:
        files[path.name] = path.read_text()
with gzip.open(output / "capture.json.gz", "wt") as file:
    json.dump(files, file)
(output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
(output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

report = [
    "# Android JNI performance",
    "",
    f"{manifest['pairs']} alternating direct bionic and same-thread GNU pairs per concurrency level.",
    "",
    "| Threads | Case | Direct median (µs/call) | Same-thread median (µs/call) | Median paired overhead |",
    "| ---: | --- | ---: | ---: | ---: |",
]
for row in comparisons:
    v = row["batch_median_ns_per_call"]
    report.append(
        f"| {row['threads']} | {row['case']} | {v['direct'] / 1000:.3f} | "
        f"{v['domain'] / 1000:.3f} | {v['paired_median_overhead_pct']:.1f}% |"
    )
report += [
    "",
    "Both DSOs use the same workload source. Compiler and libc differences contribute to the observed overhead. Raw samples and process CPU are in the capture.",
    "",
]
(output / "REPORT.md").write_text("\n".join(report))
(output / "sha256.json").write_text(
    json.dumps(
        {
            str(path.relative_to(output)): hashlib.sha256(
                path.read_bytes()
            ).hexdigest()
            for path in sorted(output.rglob("*"))
            if path.is_file() and path.name != "sha256.json"
        },
        indent=2,
    )
    + "\n"
)
print(output / "REPORT.md")
