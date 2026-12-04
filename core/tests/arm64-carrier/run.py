"""Run the ARM64 experiment on one named Android device and save only its logs."""

import argparse
import gzip
import hashlib
import os
import re
import subprocess
import sys
import time
import uuid
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("apk", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL"))
parser.add_argument("--rounds", type=int, default=3)
parser.add_argument(
    "--art-events",
    action="store_true",
    help="run GC, JVMTI suspension and ART sampling per round, then one observer-free control each",
)
parser.add_argument(
    "--require-reaped",
    action="store_true",
    help="require both GNU carrier descriptors to be retired in every run",
)
parser.add_argument(
    "--installed",
    action="store_true",
    help="use an already installed copy of this APK",
)
args = parser.parse_args()
if not args.serial or args.rounds < 1:
    parser.error("set --serial or ANDROID_SERIAL and choose at least one run")
package = "dev.glibcworker.hosttp"


def adb(*arguments, timeout=60):
    return subprocess.check_output(
        ["adb", "-s", args.serial, *arguments], text=True, timeout=timeout
    ).strip()


def lines_since(marker):
    lines = adb(
        "logcat", "-d", "-v", "threadtime", "-s", "GWHostTP:I"
    ).splitlines()
    for i, line in enumerate(lines):
        if line.endswith(marker):
            pid = line.split()[2]
            return [row for row in lines[i:] if row.split()[2:3] == [pid]]
    return []


def check_art_result(log, lines, event, control, nonce):
    expected = [
        f"art_event={event} pc_observer={str(not control).lower()}",
        "art_resume tls_before_java=1 tls_after_java=1 callback=42",
        "gnu_carriers_reaped=2",
        "gnu_jni_xxh64_abc=44bc2cf5ad770999",
        "gnu_jni_unregistered=1",
    ]
    if any(
        not any(line.endswith(value) for line in lines) for value in expected
    ):
        raise SystemExit(f"Incomplete ART event evidence: {args.output}")
    if event != "sample":
        return
    tid = next(
        int(m[1])
        for line in lines
        if (m := re.search(r"art_window tid=(\d+) bytes=16$", line))
    )
    data = subprocess.check_output(
        [
            "adb",
            "-s",
            args.serial,
            "exec-out",
            "run-as",
            package,
            "cat",
            "files/art-sampling.trace",
        ],
        timeout=30,
    )
    trace = args.output.with_name(f"{args.output.stem}-{nonce}.trace.gz")
    with trace.open("xb") as fp:
        fp.write(gzip.compress(data, mtime=0))
    checker = Path(__file__).with_name("art-events") / "check-trace.py"
    result = subprocess.check_output(
        [sys.executable, checker, trace, str(tid)], text=True
    )
    print("art_trace=" + result.strip(), file=log, flush=True)


def run_round(log, event=None, control=False):
    nonce = uuid.uuid4().hex
    if event:
        launch = adb(
            "shell",
            "am",
            "instrument",
            "-w",
            "-e",
            "event",
            event,
            "-e",
            "observerControl",
            str(control).lower(),
            "-e",
            "run",
            nonce,
            package + "/.EventInstrumentation",
        )
    else:
        launch = adb(
            "shell",
            "am",
            "start",
            "-S",
            "-W",
            "-n",
            package + "/.Probe",
            "--es",
            "run",
            nonce,
        )
    deadline = time.monotonic() + 60
    lines = []
    while time.monotonic() < deadline:
        lines = lines_since("BEGIN=" + nonce)
        if any(
            "RESULT=" in line or "last unexpected signal" in line
            for line in lines
        ):
            break
        time.sleep(0.25)
    if lines:
        log.write("\n".join(lines) + "\n")
    else:
        print(
            f"No BEGIN marker for {nonce}. Activity manager reported:\n{launch}",
            file=log,
        )
    log.flush()
    if not any("RESULT=PASS carriers=0,0" in line for line in lines):
        raise SystemExit(f"Probe failed or timed out. See {args.output}")
    if event:
        if (
            "INSTRUMENTATION_CODE: -1" not in launch
            or f"run={nonce}" not in launch
        ):
            raise SystemExit(f"Instrumentation failed: {launch}")
        check_art_result(log, lines, event, control, nonce)
    if args.require_reaped and not any(
        line.endswith("gnu_carriers_reaped=2") for line in lines
    ):
        raise SystemExit(
            f"Carrier retirement was not observed. See {args.output}"
        )


if adb("shell", "getprop", "ro.product.cpu.abi") != "arm64-v8a":
    raise SystemExit("The device must be ARM64")
present = (
    "package:" + package
    in adb("shell", "pm", "list", "packages", package).splitlines()
)
if present != args.installed:
    raise SystemExit(
        "Use --installed for an existing probe, or install into a device with no probe"
    )
args.output.parent.mkdir(parents=True, exist_ok=True)
with args.output.open("x") as log:
    if not present:
        print(
            adb(
                "install",
                "--no-incremental",
                str(args.apk.resolve()),
                timeout=120,
            )
        )
    try:
        path = adb("shell", "pm", "path", package).removeprefix("package:")
        digest = hashlib.sha256(args.apk.read_bytes()).hexdigest()
        if adb("shell", "sha256sum", path).split()[0] != digest:
            raise SystemExit("Installed APK checksum mismatch")
        print("apk_sha256=" + digest, file=log)
        for prop in [
            "ro.product.model",
            "ro.build.version.release",
            "ro.build.version.sdk",
        ]:
            print(prop + "=" + adb("shell", "getprop", prop), file=log)
        if args.art_events:
            modes = ["gc", "suspend", "sample"]
            for i in range(args.rounds):
                for event in modes:
                    run_round(log, event)
                modes = modes[1:] + modes[:1]
            for event in modes:
                run_round(log, event, control=True)
        else:
            for _ in range(args.rounds):
                run_round(log)
    finally:
        adb("shell", "am", "force-stop", package)
        if not present and adb("uninstall", package) != "Success":
            raise SystemExit("Could not remove the temporary probe")
