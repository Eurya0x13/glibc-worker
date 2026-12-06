"""Build the production Zig load planner for standalone Core fixtures."""

import argparse
import os
from pathlib import Path
import subprocess

CORE = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--target", default="native")
    args = parser.parse_args()
    output = args.output.resolve()
    subprocess.run(
        [
            os.environ.get("ZIG", "zig"),
            "build",
            "--build-file",
            str(CORE / "build.zig"),
            "bootstrap-plan",
            "--prefix",
            str(output),
            "--cache-dir",
            str(output / "zig-cache"),
            "--global-cache-dir",
            str(CORE / "build/zig-global-cache"),
            f"-Dtarget={args.target}",
            "-Dcpu=baseline",
        ],
        check=True,
    )


if __name__ == "__main__":
    main()
