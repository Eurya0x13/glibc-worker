"""Check the ART collection and binary method trace after a game JVM call."""

import argparse
import gzip
import json
import re
import subprocess
import sys
from pathlib import Path

from verify import event_lines

DECODER = Path(__file__).resolve().parents[1] / "art-events/check-trace.py"


def observation(lines, nonce, pid):
    lines = event_lines(lines)
    marker = re.compile(
        rf"\bPOST_VM_WORK nonce={re.escape(nonce)} pid={pid} "
        r"tid=(\d+) collections=(\d+) trace_bytes=(\d+)$"
    )
    matches = [
        (i, hit.groups())
        for i, line in enumerate(lines)
        if (hit := marker.search(line))
    ]
    if len(matches) != 1:
        raise ValueError("Missing or ambiguous ART workload")

    index, fields = matches[0]
    resumed = re.compile(rf"\bART_JNI_RESUMED pid={pid}\b")
    finished = re.compile(rf"\bART_RESUMED pid={pid}\b")
    if not any(resumed.search(line) for line in lines[:index]) or not any(
        finished.search(line) for line in lines[index + 1 :]
    ):
        raise ValueError("ART workload is outside the verified return window")

    tid, collections, size = map(int, fields)
    if tid <= 0 or collections <= 0 or size <= 0:
        raise ValueError("Incomplete ART collection or trace")
    return tid, collections, size


def trace_result(trace, tid, collections):
    report = json.loads(
        subprocess.check_output(
            [
                sys.executable,
                DECODER,
                trace,
                str(tid),
                "--thread-name",
                "art-after-vm",
                "--method",
                "dev.glibcworker.dualvm.PostVmWork",
                "sampleWindow",
                "()V",
            ],
            text=True,
        )
    )
    return {
        "collections": collections,
        "target_tid": tid,
        "trace": trace.name,
        "method": report["sampled_method"],
        "sha256": report["sha256"],
        "target_stack_changes": report["target_stack_changes"],
    }


def verify_device_work(prefix, directory, nonce, lines, pid):
    tid, collections, size = observation(lines, nonce, pid)
    data = subprocess.check_output(
        [
            *prefix,
            "exec-out",
            "run-as",
            "dev.glibcworker.dualvm",
            "cat",
            f"files/post-vm-{nonce}.trace",
        ],
        timeout=30,
    )
    if len(data) != size:
        raise ValueError("ART trace length mismatch")
    trace = directory / f"post-vm-{nonce}.trace.gz"
    with trace.open("xb") as stream:
        stream.write(gzip.compress(data, mtime=0))
    return trace_result(trace, tid, collections)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--nonce", required=True)
    parser.add_argument("--pid", type=int, required=True)
    args = parser.parse_args()
    tid, count, size = observation(
        args.log.read_text().splitlines(), args.nonce, args.pid
    )
    if len(gzip.decompress(args.trace.read_bytes())) != size:
        raise ValueError("Archived ART trace length mismatch")
    print(json.dumps(trace_result(args.trace, tid, count), sort_keys=True))
