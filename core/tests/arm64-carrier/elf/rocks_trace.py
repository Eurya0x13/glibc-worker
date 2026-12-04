"""Trace one known ARM64 RocksDB image under GNU/Linux user-mode emulation."""

import argparse
import hashlib
import json
import re
import subprocess
import tempfile
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
CC = "aarch64-linux-gnu-gcc"
QEMU = "qemu-aarch64"
PHASES = ("LOAD", "DB", "CLOSE", "CONTROL")


def parse(trace):
    actions = {p: [] for p in PHASES}
    others = {p: Counter() for p in PHASES}
    phase = None
    control = False
    for line in trace.splitlines():
        start = re.search(r"\bGW_BEGIN_(LOAD|DB|CLOSE|CONTROL)\b", line)
        if start:
            phase = start[1]
        if "GW_VERIFIED" in line:
            phase = None
            control = True
        if phase is None:
            continue
        call = re.search(r"rt_sigaction\(([^,]+),([^,]+),[^)]+\)(.*)$", line)
        if call:
            actions[phase].append(
                {
                    "number": call[1],
                    "query": call[2] == "NULL",
                    "returned_zero": call[3].strip() == "= 0",
                }
            )
        for name in re.findall(
            r"\b(rt_sigprocmask|sigaltstack|kill|tkill|tgkill|rt_sigqueueinfo|rt_tgsigqueueinfo|clone3?)\(",
            line,
        ):
            others[phase][name] += 1
    if not control or not any(
        a["number"] == "SIGUSR1" and not a["query"] and a["returned_zero"]
        for a in actions["CONTROL"]
    ):
        raise ValueError("Trace incomplete or positive control missing")
    return {
        p: {"actions": actions[p], "other_calls": dict(others[p])}
        for p in PHASES
    }


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("elf", type=Path)
parser.add_argument(
    "--raw",
    type=Path,
    help="optional destination for the full guest syscall trace",
)
args = parser.parse_args()
elf = args.elf.resolve()
sha = hashlib.sha256(elf.read_bytes()).hexdigest()
config = HERE.parents[3] / "jvm-jni/tests/config/native-jars.json"
record = next(r for r in json.loads(config.read_text()) if r["id"] == "rocksdb")
if sha != record["targets"]["arm64-v8a"]["sha256"]:
    parser.error("Expected the pinned ARM64 RocksDB DSO")
sysroot = subprocess.check_output([CC, "-print-sysroot"], text=True).strip()
with tempfile.TemporaryDirectory() as tmp:
    probe = Path(tmp) / "rockswalk"
    subprocess.run(
        [
            CC,
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            HERE.parents[1] / "native-catalog/rockswalk.c",
            "-ldl",
            "-o",
            probe,
        ],
        check=True,
    )
    proc = subprocess.run(
        [QEMU, "-strace", "-L", sysroot, probe, elf, Path(tmp) / "db"],
        check=False,
        timeout=90,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
if args.raw:
    args.raw.write_text(proc.stdout)
if proc.returncode:
    raise SystemExit(proc.stdout[-2000:])
print(
    json.dumps(
        {
            "emulator": subprocess.check_output(
                [QEMU, "--version"], text=True
            ).splitlines()[0],
            "sha256": sha,
            "phases": parse(proc.stdout),
        },
        indent=2,
    )
)
