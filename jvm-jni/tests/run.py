"""Build or run the app-UID HotSpot smoke and JNI conformance suites."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from evidence import RunEvidence

project = Path(__file__).resolve().parents[1]
root = project.parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--group", choices=["smoke", "coverage"], required=True)
parser.add_argument("--device")
parser.add_argument("--abi", choices=["arm64-v8a", "x86_64"])
phase = parser.add_mutually_exclusive_group()
phase.add_argument("--build-only", action="store_true")
phase.add_argument("--reuse-apk", action="store_true")
parser.add_argument("--output", type=Path)
parser.add_argument("--timeout", type=int, default=240)
parser.add_argument("--jre-build", type=Path, default=project / "build")
args = parser.parse_args()
if args.build_only and not args.abi or not args.build_only and not args.device:
    parser.error("Use --build-only with --abi, or supply --device for a run")


def run():
    abi = args.abi
    if args.device:
        detected = subprocess.check_output(
            [
                "adb",
                "-s",
                args.device,
                "shell",
                "getprop",
                "ro.product.cpu.abi",
            ],
            text=True,
        ).strip()
        if detected not in ("arm64-v8a", "x86_64") or abi and abi != detected:
            raise ValueError(
                f"Unsupported or mismatched device ABI: {detected}"
            )
        abi = detected
    target = "android-x86_64" if abi == "x86_64" else abi
    smoke = args.group == "smoke"
    base = (
        project / "build/tests/system-load"
        if smoke
        else root / "android-jni/build/tests/same-thread"
    )
    native = base / target
    stage = args.jre_build.resolve()
    command = [
        sys.executable,
        project / "tests/same-thread/android.py",
        "--native",
        native,
        "--system-load" if smoke else "--jni-domain",
    ]
    if not args.reuse_apk:
        sdk = os.getenv("ANDROID_HOME") or os.getenv("ANDROID_SDK_ROOT")
        ndk = Path(
            subprocess.check_output(
                [sys.executable, root / "scripts/target.py", "--ndk"], text=True
            ).strip()
        )
        if not sdk:
            sdk = ndk.parents[1]
        if stage == project / "build":
            subprocess.run(
                [sys.executable, project / "tests/scripts/prepare-jre.py"],
                env={**os.environ, "GW_ABI": abi},
                check=True,
            )
        package = project / "build" / abi / "compat/domain-runtime.json"
        key = json.loads(package.read_text())["runtime"]["key"]
        runtime = root / "core/build/domain-runtime" / abi / key
        jdk = (
            os.getenv("JAVA_HOME")
            or Path(shutil.which("javac")).resolve().parents[1]
        )
        subprocess.run(
            [
                sys.executable,
                root / "android-jni/tests/same-thread/build.py",
                "--android",
                "--abi",
                abi,
                "--jdk",
                jdk,
                "--ndk",
                ndk,
                "--runtime",
                runtime,
                "--jre-build",
                stage,
                *(["--system-load"] if smoke else []),
            ],
            check=True,
        )
        command.extend(
            [
                "--runtime",
                runtime,
                "--gradle",
                project / "tests/android/gradlew",
                "--sdk",
                sdk,
                "--jre-assets",
                stage / "tests/android/assets/android-jre",
                "--jre-libs",
                stage / "tests/android/jniLibs" / abi,
            ]
        )
    if args.build_only:
        subprocess.run([*command, "--build-only"], check=True)
        return
    subprocess.run(
        [
            *command,
            "--serial",
            args.device,
            "--timeout",
            str(args.timeout),
            "--output",
            output,
            *(["--reuse-apk"] if args.reuse_apk else []),
        ],
        check=True,
    )


if args.build_only:
    run()
else:
    output = (args.output or project / "build/tests" / args.group).resolve()
    with RunEvidence(output, group=args.group) as evidence:
        run()
        evidence.finish(json.loads((output / "summary.json").read_text()))
