"""Build the same Zig JVM adapter object that the SDK uses."""

import argparse
import os
import subprocess
from pathlib import Path

project = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("prefix", type=Path)
parser.add_argument("--target", default="native")
args = parser.parse_args()
prefix = args.prefix.resolve()
subprocess.run(
    [
        os.environ.get("ZIG", "zig"),
        "build",
        "--build-file",
        str(project / "build.zig"),
        "--prefix",
        str(prefix),
        "--cache-dir",
        str(prefix / "zig-cache"),
        "--global-cache-dir",
        str(project / "build/zig-global-cache"),
        "-Dtarget=" + args.target,
        "-Dcpu=baseline",
    ],
    check=True,
)
