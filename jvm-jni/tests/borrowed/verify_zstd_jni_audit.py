"""Compare captured guest JNI pointers against guarded host allocations."""

import argparse
from collections import Counter
from pathlib import Path


def fields(line):
    return dict(item.split("=", 1) for item in line.split()[1:])


def integer(row, key):
    return int(row[key], 0)


def verify(path, required_mode=None):
    active = {}
    matched = Counter()
    critical = Counter()
    critical_calls = {}
    copies = Counter()
    modes = Counter()
    tags = Counter()
    with path.open(errors="strict") as stream:
        for number, line in enumerate(stream, 1):
            if line.startswith("PTR_AUDIT "):
                row = fields(line)
                if row["phase"] not in ("fixture-pre-jni", "fixture-post-jni"):
                    continue
                key = (integer(row, "tid"), integer(row, "actual"))
                if integer(row, "expected") != key[1]:
                    raise AssertionError(
                        f"line {number}: host pointer mismatch"
                    )
                if row["phase"] == "fixture-pre-jni":
                    if key in active:
                        raise AssertionError(
                            f"line {number}: duplicate active buffer {key}"
                        )
                    active[key] = {
                        "id": integer(row, "id"),
                        "pos": integer(row, "offset"),
                        "seen": set(),
                        "call": None,
                    }
                else:
                    info = active.pop(key, None)
                    if info is None or info["seen"] not in (
                        {"src-pre", "src", "src-jni"},
                        {"dst-pre", "dst", "dst-jni"},
                    ):
                        raise AssertionError(
                            f"line {number}: missing JNI observations for {key}: {info}"
                        )
                    if info["id"] != integer(row, "id") or info[
                        "pos"
                    ] != integer(row, "offset"):
                        raise AssertionError(
                            f"line {number}: host lifecycle mismatch: {row}"
                        )
                continue
            if not line.startswith("ZSTD_JNI_AUDIT "):
                continue
            row = fields(line)
            if integer(row, "invalid") or not integer(row, "called"):
                raise AssertionError(
                    f"line {number}: invalid or incomplete native call: {row}"
                )
            before = integer(row, "before")
            after = integer(row, "after")
            pos = integer(row, "pos")
            limit = integer(row, "limit")
            length = integer(row, "length")
            if (
                not before
                or before != after
                or integer(row, "effective") != before + pos
                or integer(row, "tag8") != before >> 56
                or integer(row, "high16") != before >> 48
                or integer(row, "low56") != before & 0x00FFFFFFFFFFFFFF
                or integer(row, "low48") != before & 0x0000FFFFFFFFFFFF
                or not 0 <= pos <= limit <= length
                or not 0 <= integer(row, "after_pos") <= limit
            ):
                raise AssertionError(
                    f"line {number}: pointer or bounds mismatch: {row}"
                )
            tags[(row["path"], before >> 56)] += 1
            if row["path"] == "direct":
                if integer(row, "pinned") != before or integer(
                    row, "guarded_copy"
                ):
                    raise AssertionError(
                        f"line {number}: unexpected direct pointer: {row}"
                    )
                key = (integer(row, "tid"), before)
                info = active.get(key)
                if info is None or info["pos"] != pos:
                    raise AssertionError(
                        f"line {number}: guest pointer has no matching active host allocation: {row}"
                    )
                call = (row["op"], integer(row, "call"))
                if (
                    info["call"] not in (None, call)
                    or row["role"] in info["seen"]
                ):
                    raise AssertionError(
                        f"line {number}: inconsistent direct call: {row}"
                    )
                info["call"] = call
                info["seen"].add(row["role"])
                matched[(row["op"], row["role"])] += 1
            elif row["path"] == "critical":
                mode = 2 if row["role"] == "src" else 0
                pinned = integer(row, "pinned")
                guarded = integer(row, "guarded_copy")
                allocation = integer(row, "guard_allocation")
                if (
                    guarded not in (0, 1)
                    or not pinned
                    or (guarded == 0 and (before != pinned or allocation))
                    or (
                        guarded == 1
                        and (not allocation or before != allocation + 64)
                    )
                ):
                    raise AssertionError(
                        f"line {number}: invalid critical working buffer: {row}"
                    )
                if (
                    integer(row, "released") != pinned
                    or integer(row, "released_ref") != integer(row, "ref")
                    or integer(row, "requested") != pinned
                    or integer(row, "requested_ref") != integer(row, "ref")
                    or integer(row, "mode") != mode
                    or integer(row, "copy") not in (0, 1)
                ):
                    raise AssertionError(
                        f"line {number}: critical pin/release mismatch: {row}"
                    )
                critical[(row["op"], row["role"])] += 1
                copies[integer(row, "copy")] += 1
                modes["copy" if guarded else "raw"] += 1
                call = (integer(row, "tid"), row["op"], integer(row, "call"))
                roles = critical_calls.setdefault(call, set())
                if row["role"] in roles:
                    raise AssertionError(
                        f"line {number}: duplicated critical role: {row}"
                    )
                roles.add(row["role"])
            else:
                raise AssertionError(f"line {number}: unknown path: {row}")
    if active:
        raise AssertionError(f"buffers still active: {len(active)}")
    if required_mode and set(modes) != {required_mode}:
        raise AssertionError(
            f"expected critical mode {required_mode}, observed {dict(modes)}"
        )
    for (_, op, _), roles in critical_calls.items():
        expected = (
            {"src", "dst"} if op in ("compress", "decompress") else {"dst"}
        )
        if roles != expected:
            raise AssertionError(f"incomplete critical {op} call: {roles}")
    for op in ("compress", "decompress"):
        for role in ("src-pre", "dst-pre", "src", "dst", "src-jni", "dst-jni"):
            if not matched[(op, role)]:
                raise AssertionError(f"no direct {op}/{role} observations")
        for role in ("src", "dst"):
            if not critical[(op, role)]:
                raise AssertionError(f"no critical {op}/{role} observations")
    for op in ("endStream", "flushStream"):
        if not critical[(op, "dst")]:
            raise AssertionError(f"no critical {op} observations")
    print("Verified direct guest pointers:", dict(matched))
    print("Verified critical pins and releases:", dict(critical))
    print("Critical isCopy values:", dict(copies))
    print("Critical diagnostic modes:", dict(modes))
    print(
        "Observed tag bytes:",
        {f"{path}/0x{tag:02x}": n for (path, tag), n in tags.items()},
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--critical-mode", choices=("raw", "copy"))
    args = parser.parse_args()
    verify(args.log, args.critical_mode)
