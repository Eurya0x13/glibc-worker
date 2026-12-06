"""Build the production loader object for standalone fixtures."""

import argparse
from pathlib import Path
import os
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PROJECT = ROOT / "bionic-dlopen"
MACHINES = {"arm64-v8a": "aarch64", "x86_64": "x86_64"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("object", type=Path)
    parser.add_argument("--target", default="native")
    parser.add_argument("--metadata-abi", choices=MACHINES)
    parser.add_argument("--classifier-only", action="store_true")
    args = parser.parse_args()
    output = args.object.resolve()
    prefix = output.parent / "elf-route-build"

    command = [
        os.environ.get("ZIG", "zig"),
        "build",
        "--build-file",
        str(PROJECT / "build.zig"),
        "--prefix",
        str(prefix),
        "--cache-dir",
        str(prefix / "cache"),
        "--global-cache-dir",
        str(PROJECT / "build/zig-global-cache"),
        "-Dcpu=baseline",
        f"-Dtarget={args.target}",
    ]
    if args.metadata_abi:
        command.append(f"-Dmetadata-machine={MACHINES[args.metadata_abi]}")
    if args.classifier_only:
        command.append("-Dclassifier-only=true")
    subprocess.run(command, check=True)
    obj = prefix / "elf_route.o"
    if obj != output:
        shutil.copyfile(obj, output)


if __name__ == "__main__":
    main()
