"""Validate actual System.load hooks against the same-thread dual-libc transport."""

import argparse
import datetime
import hashlib
import json
import os
import subprocess
from pathlib import Path


def reported_conflicts(output, location):
    dependency = "libgw_system_dependency.so"
    first = f"{location}/system-dependencies/a"
    second = f"{location}/system-dependencies/b"
    paths = [
        f"{directory}/{name}"
        for directory in (first, second)
        for name in ("module.so", dependency)
    ]
    reports = [
        line
        for line in output.splitlines()
        if "Guest dependency conflict" in line
        and all(path in line for path in paths)
    ]
    return all(
        any(
            line.index(f"{loaded}/{dependency}")
            < line.index(f"{incoming}/{dependency}")
            for line in reports
        )
        for loaded, incoming in ((first, second), (second, first))
    )


source = Path(__file__).resolve().parent
root = source.parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--build", type=Path, required=True)
parser.add_argument("--jdk", type=Path, required=True)
parser.add_argument(
    "--zstd-roundtrip",
    type=Path,
    metavar="UPSTREAM_JAR",
    help="Measure the 4 KiB same-thread workload with the pinned zstd-jni JAR",
)
args = parser.parse_args()
build = args.build.resolve()
manifest = json.loads((build / "manifest.json").read_text())
if not manifest.get("system_load"):
    parser.error("Build with --system-load first")
for name, digest in manifest["sha256"].items():
    if hashlib.sha256(Path(name).read_bytes()).hexdigest() != digest:
        parser.error(f"Changed build input: {name}; rebuild before measuring")
if manifest["host_libc"] != "glibc":
    parser.error("This fixture requires a Linux glibc Host")
identity = hashlib.sha256((build / "manifest.json").read_bytes()).hexdigest()[
    :16
]
stamp = datetime.datetime.now(datetime.UTC).strftime("%Y%m%dT%H%M%S%fZ")
evidence = build / "runs" / stamp
evidence.mkdir(parents=True)
(evidence / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
runtime = Path(manifest["runtime"])
environment = os.environ.copy()
environment.pop("GW_DOMAIN_MODE", None)
home = args.jdk.resolve()
environment["LC_ALL"] = "C.UTF-8"
env = {
    "GW_CONFORMANCE": str(build / "conformance.so"),
    "GW_JAVA_HOME": str(home),
    "GW_JVM_LIB": str(home / "lib/server/libjvm.so"),
    "GW_JAVA_BOOT_LIB": str(home / "lib"),
    "GW_DOMAIN_JAR": str(build / "domain-probe.jar"),
}
native = [
    str(build / "host"),
    str(runtime / manifest["loader"]),
    str(runtime) + ":" + str(build),
    str(build / "guest"),
    str(build / "probe.so"),
]


location = str(build)
env.update(
    GW_SYSTEM_JAR=location + "/system-fixture.jar",
    GW_SYSTEM_IMAGE=location + "/system-load.so",
    GW_SYSTEM_REJECT=location + "/system-reject.so",
    GW_SYSTEM_ORDINARY="",
)


def execute(settings):
    return subprocess.run(
        native,
        env={**environment, **settings},
        cwd=build,
        capture_output=True,
        text=True,
        timeout=130,
        check=False,
    )


if args.zstd_roundtrip:
    from zstd_roundtrip import benchmark

    benchmark(args, manifest, evidence, env, execute)
    print(evidence)
    raise SystemExit(0)

results = []
for requested in (None, "domain"):
    mode = "domain" if requested is None else requested
    label = "default" if requested is None else requested
    settings = {
        **env,
        "GW_THREADS": "1",
        "GW_BENCH": "0",
        "GW_SYSTEM_LOAD_REGRESSIONS": "1",
    }
    if requested is not None:
        settings["GW_DOMAIN_MODE"] = requested
    completed = execute(settings)
    (evidence / (label + ".stdout")).write_text(completed.stdout)
    (evidence / (label + ".stderr")).write_text(completed.stderr)
    output = completed.stdout + completed.stderr
    selection = [
        json.loads(line.removeprefix("JNI_DOMAIN_SELECTION "))
        for line in output.splitlines()
        if line.startswith("JNI_DOMAIN_SELECTION ")
    ]
    if selection != [{"requested": label, "backend": mode}]:
        raise SystemExit(f"Wrong backend selection: {label}; {evidence}")
    rows = [
        json.loads(line.removeprefix("SYSTEM_LOAD_RESULT "))
        for line in output.splitlines()
        if line.startswith("SYSTEM_LOAD_RESULT ")
    ]
    life = [
        json.loads(line.removeprefix("SYSTEM_LOAD_LIFECYCLE "))
        for line in output.splitlines()
        if line.startswith("SYSTEM_LOAD_LIFECYCLE ")
    ]
    regressions = [
        json.loads(line.removeprefix("SYSTEM_LOAD_REGRESSIONS "))
        for line in output.splitlines()
        if line.startswith("SYSTEM_LOAD_REGRESSIONS ")
    ]
    if (
        completed.returncode
        or len(rows) != 1
        or rows[0]["result"] != "PASS"
        or rows[0]["cycles"] != 3
        or rows[0]["active_modules"]
        or rows[0]["live_closures"]
        or rows[0]["bionic_passthrough"]
        or regressions
        != [
            {
                "result": "PASS",
                "unicode_paths": 2,
                "conflict_orders": 2,
                "shared_dependency": True,
            }
        ]
        or not reported_conflicts(output, location)
        or len(life) != 1
        or not life[0]["vm_destroyed"]
        or life[0]["domains_created"] < 2
        or "WARNING in native method" in output
        or "handler modified" in output
    ):
        raise SystemExit(
            f"System.load {mode} failed: exit={completed.returncode}; {evidence}"
        )
    results.append(
        {
            "backend": mode,
            "selection": label,
            "contract": rows[0],
            "regressions": regressions[0],
            "lifecycle": life[0],
            "command": completed.args,
        }
    )
    print(label, rows[0], regressions[0], life[0], flush=True)
(evidence / "summary.json").write_text(
    json.dumps(
        {
            "result": "PASS",
            "build": identity,
            "execution": "desktop-linux",
            "results": results,
            "production_ready": False,
        },
        indent=2,
    )
    + "\n"
)
print(evidence)
