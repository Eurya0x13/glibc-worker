"""Prepare the original zstd-jni artifact and validate HotSpot timing windows."""

import hashlib
import json
import re
import shutil
import statistics
import subprocess
import tempfile
import zipfile
from contextlib import ExitStack
from pathlib import Path

SOURCE = Path(__file__).resolve().parent
JAR_SHA256 = "8d6feb1da335f3ab13c584c613e23c7b3c61b392e37956872057baf8f0ca1d6f"


def prepare(jar, abi, jdk, stage):
    if hashlib.sha256(jar.read_bytes()).hexdigest() != JAR_SHA256:
        raise ValueError("Expected the original zstd-jni 1.5.7-6 JAR")
    profile = json.loads((SOURCE.parent / "config/targets.json").read_text())[
        abi
    ]
    with zipfile.ZipFile(jar) as archive:
        image = archive.read(profile["zstd_resource"])

    if hashlib.sha256(image).hexdigest() != profile["zstd_sha256"]:
        raise ValueError("Unexpected bundled zstd JNI image")
    (stage / "zstd.so").write_bytes(image)
    shutil.copyfile(jar, stage / "zstd.jar")

    # The child ClassLoader owns both the workload and the original JNI classes.
    mf = stage / "MANIFEST.MF"
    mf.write_text("Manifest-Version: 1.0\nClass-Path: zstd.jar\n\n")
    subprocess.run(
        [
            jdk / "bin/javac",
            "--release",
            "8",
            "-classpath",
            jar,
            "-d",
            stage,
            SOURCE / "ZstdRoundtrip.java",
        ],
        check=True,
    )
    subprocess.run(
        [
            jdk / "bin/jar",
            "cfm",
            stage / "workload.jar",
            mf,
            "-C",
            stage,
            "ZstdRoundtrip.class",
        ],
        check=True,
    )


def analyze(output):
    def records(marker):
        return [
            json.loads(line.removeprefix(marker + " "))
            for line in output.splitlines()
            if line.startswith(marker + " ")
        ]

    windows = records("ZSTD_ROUNDTRIP")
    compiled = [
        int(t)
        for t in re.findall(
            r"^\[(\d+)ns\]\[jit,compilation\s*\]", output, re.MULTILINE
        )
    ]
    lifecycle = records("SYSTEM_LOAD_LIFECYCLE")
    if (
        not compiled
        or [row[0] for row in windows] != [100, 400] + [4096] * 7
        or records("JNI_DOMAIN_SELECTION")
        != [{"requested": "domain", "backend": "domain"}]
        or records("SYSTEM_BENCH_RESULT")
        != [{"result": "PASS", "direct": False, "loads": 1, "unloads": 1}]
        or len(lifecycle) != 1
        or not lifecycle[0]["vm_destroyed"]
    ):
        raise ValueError("Missing zstd workload, JIT or lifecycle evidence")

    phases = ["startup"] * 2 + ["warmup"] * 3 + ["measured"] * 4
    rows = []
    last = 0
    for i, (calls, start, end) in enumerate(windows):
        if not last <= start < end:
            raise ValueError("Overlapping or empty zstd timing windows")
        last = end
        rows.append(
            {
                "phase": phases[i],
                "calls": calls,
                "start_ns": start,
                "end_ns": end,
                "wall_ns_per_roundtrip": (end - start) / calls,
                "jit_events": sum(start <= t < end for t in compiled),
            }
        )

    # HotSpot's timenanos decorator and System.nanoTime must identify the
    # same clock on this target. Require a visible startup/warmup event
    # before reporting an event-free measured window.
    if not any(row["jit_events"] for row in rows[:5]):
        raise ValueError("No JIT events aligned with startup or warmup")

    measured = rows[5:]
    quiet = all(row["jit_events"] == 0 for row in measured)
    return {
        "windows": rows,
        "status": "steady" if quiet else "compilation-observed",
        "median_ns_per_roundtrip": statistics.median(
            row["wall_ns_per_roundtrip"] for row in measured
        )
        if quiet
        else None,
    }


def benchmark(args, manifest, evidence, env, execute, *, adb, remote, payload):
    jar = args.zstd_roundtrip.resolve()
    with ExitStack() as cleanup:
        stage = Path(cleanup.enter_context(tempfile.TemporaryDirectory()))
        prepare(jar, manifest["abi"], args.jdk.resolve(), stage)

        location = str(stage)
        if adb:
            location = remote
            subprocess.run([*adb, "shell", "mkdir", remote], check=True)
            cleanup.callback(
                subprocess.run, [*adb, "shell", "rm", "-r", remote], check=True
            )
            subprocess.run(
                [*adb, "push", str(payload) + "/.", remote], check=True
            )
            subprocess.run(
                [
                    *adb,
                    "push",
                    stage / "workload.jar",
                    stage / "zstd.jar",
                    stage / "zstd.so",
                    Path(manifest["runtime"]) / "libpthread.so.0",
                    remote + "/",
                ],
                check=True,
            )

        settings = {
            **env,
            "GW_THREADS": "1",
            "GW_BENCH": "1",
            "GW_BENCH_DIRECT": "0",
            "GW_DOMAIN_MODE": "domain",
            "GW_ZSTD_ROUNDTRIP": "1",
            "GW_SYSTEM_JAR": location + "/workload.jar",
            "GW_SYSTEM_IMAGE": location + "/zstd.so",
            "JAVA_TOOL_OPTIONS": "-Xlog:jit+compilation=debug:stderr:timenanos,tags",
        }
        result = execute(settings)
        (evidence / "zstd.stdout").write_text(result.stdout)
        (evidence / "zstd.stderr").write_text(result.stderr)
        result.check_returncode()
        summary = analyze(result.stdout + "\n" + result.stderr)
        summary.update(jar_sha256=JAR_SHA256, abi=manifest["abi"])
        (evidence / "zstd.json").write_text(
            json.dumps(summary, indent=2) + "\n"
        )
        if summary["status"] != "steady":
            raise SystemExit(f"Compilation during measurement; see {evidence}")
