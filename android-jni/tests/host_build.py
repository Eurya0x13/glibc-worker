"""Invoke the project's build graph for native test fixtures."""

import os
import shutil
import subprocess
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]


def build(
    output, target="native", project=PROJECT, *, guest=False, guest_plans=False
):
    compiler = shutil.which(os.environ.get("ZIG", "zig"))
    if not compiler:
        raise SystemExit("Install Zig 0.16.0 for JNI native tests")
    output = Path(output).resolve()
    step = (
        "guest-native-plans"
        if guest_plans
        else "guest-handoff"
        if guest
        else "host-store"
    )
    prefix = output.parent / ("stage-" + step + "-" + target)
    command = [
        compiler,
        "build",
        "--build-file",
        str(Path(project) / "build.zig"),
        "--prefix",
        str(prefix),
        "--cache-dir",
        str(output.parent / "zig-cache"),
        "--global-cache-dir",
        str(PROJECT / "build/zig-global-cache"),
        step,
        "-Dcpu=baseline",
    ]
    if target != "native":
        command.append("-Dtarget=" + target)
    subprocess.run(command, check=True)
    shutil.copyfile(prefix / (step.replace("-", "_") + ".o"), output)
