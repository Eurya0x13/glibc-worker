"""Decode the ARM64 fixture's non-streaming ART sampling trace."""

import argparse
import gzip
import hashlib
import json
import struct
from pathlib import Path

CARRIER = ("dev.glibcworker.hosttp.Probe", "carrier", "(I)I")


def inspect(
    data,
    tid,
    *,
    thread_name="tp-0",
    method=CARRIER,
):
    text, binary = data.split(b"*end\n", 1)
    metadata, symbols = text.decode().split("*methods\n")
    options, threads = metadata.split("*threads\n")
    if "data-file-overflow=false" not in options.splitlines():
        raise ValueError("ART trace is truncated or missing its overflow flag")

    aliases = [
        line.split("\t", 1)
        for line in threads.splitlines()
        if int(line.split("\t", 1)[0]) & 0xFFFF == tid & 0xFFFF
    ]
    if aliases != [[str(tid), thread_name]]:
        raise ValueError(f"target TID is absent or ambiguous: {aliases}")
    methods = [
        int(fields[0], 16)
        for line in symbols.splitlines()
        if tuple((fields := line.split("\t"))[1:4]) == method
    ]
    if len(methods) != 1:
        raise ValueError(f"trace lacks a unique target method: {method}")

    magic, version, offset = struct.unpack_from("<4sHH", binary)
    if magic != b"SLOW" or version not in (2, 3) or offset < 16:
        raise ValueError("unknown ART method trace header")
    stride = 10 if version == 2 else struct.unpack_from("<H", binary, 16)[0]
    if (
        stride not in (10, 14)
        or offset > len(binary)
        or (len(binary) - offset) % stride
    ):
        raise ValueError("invalid record layout")

    records = []
    for pos in range(offset, len(binary), stride):
        thread, value = struct.unpack_from("<HI", binary, pos)
        if thread == tid & 0xFFFF:
            records.append(value)
    if not records or records[-1] != methods[0]:
        raise ValueError(f"last sampled target stack does not end in {method}")
    return {
        "sha256": hashlib.sha256(data).hexdigest(),
        "tid": tid,
        "sampled_method": f"{method[0]}.{method[1]}{method[2]}",
        "method_id": methods[0],
        "target_stack_changes": len(records),
        "version": version,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("tid", type=int)
    parser.add_argument("--thread-name", default="tp-0")
    parser.add_argument(
        "--method",
        nargs=3,
        default=CARRIER,
        metavar=("CLASS", "NAME", "SIGNATURE"),
    )
    args = parser.parse_args()
    data = args.trace.read_bytes()
    if args.trace.suffix == ".gz":
        data = gzip.decompress(data)
    summary = inspect(
        data,
        args.tid,
        thread_name=args.thread_name,
        method=tuple(args.method),
    )
    if tuple(args.method) == CARRIER:
        summary["native_method"] = summary.pop("sampled_method")
    print(json.dumps(summary, sort_keys=True))
