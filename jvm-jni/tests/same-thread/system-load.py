"""Validate actual System.load hooks against the same-thread dual-libc transport."""

import argparse
import datetime
import hashlib
import json
import os
import shlex
import shutil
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
parser.add_argument("--serial")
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
android = manifest["host_libc"] == "bionic"
if android != bool(args.serial):
    parser.error("Android requires --serial; desktop must omit it")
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
adb = remote = payload = None
if android:
    adb = ["adb", "-s", args.serial]
    remote = "/data/local/tmp/gw-production-jni-" + (
        stamp if args.zstd_roundtrip else identity
    )
    payload = build / "payload"
    payload.mkdir(exist_ok=True)
    home = payload / "jre"
    (home / "lib/server").mkdir(parents=True, exist_ok=True)
    assets = Path(manifest["jre_build"]) / "tests/android/assets/android-jre"
    libs = (
        Path(manifest["jre_build"]) / "tests/android/jniLibs" / manifest["abi"]
    )
    for item in ["release", "conf", "lib/modules", "lib/tzdb.dat"]:
        if (assets / item).is_dir():
            shutil.copytree(assets / item, home / item, dirs_exist_ok=True)
        else:
            shutil.copyfile(assets / item, home / item)
    for name in ["jvm", "java", "verify", "net", "nio", "zip", "jimage"]:
        filename = "lib" + name + ".so"
        shutil.copyfile(
            libs / filename,
            home / "lib" / ("server/" if name == "jvm" else "") / filename,
        )
    for name in [
        "host",
        "guest",
        "probe.so",
        "conformance.so",
        "system-load.so",
        "system-reject.so",
        "system-ordinary.so",
        "system-fixture.jar",
        "domain-probe.jar",
        "libgcc_s.so.1",
    ]:
        shutil.copyfile(build / name, payload / name)
    shutil.copytree(
        build / "system-dependencies",
        payload / "system-dependencies",
        dirs_exist_ok=True,
    )
    for name in [manifest["loader"], "libc.so.6", "libm.so.6"]:
        shutil.copyfile(runtime / name, payload / name)
    if not args.zstd_roundtrip:
        subprocess.run([*adb, "shell", "mkdir", "-p", remote], check=True)
        subprocess.run([*adb, "push", str(payload) + "/.", remote], check=True)
    env = {
        "GW_CONFORMANCE": remote + "/conformance.so",
        "GW_JAVA_HOME": remote + "/jre",
        "GW_JVM_LIB": remote + "/jre/lib/server/libjvm.so",
        "GW_JAVA_BOOT_LIB": remote + "/jre/lib",
        "GW_DOMAIN_JAR": remote + "/domain-probe.jar",
        "LD_LIBRARY_PATH": remote + "/jre/lib:" + remote + "/jre/lib/server",
    }
    native = [
        "/system/bin/linker64",
        remote + "/host",
        remote + "/" + manifest["loader"],
        remote,
        remote + "/guest",
        remote + "/probe.so",
    ]
else:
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


location = remote if android else str(build)
env.update(
    GW_SYSTEM_JAR=location + "/system-fixture.jar",
    GW_SYSTEM_IMAGE=location + "/system-load.so",
    GW_SYSTEM_REJECT=location + "/system-reject.so",
    GW_SYSTEM_ORDINARY=location + "/system-ordinary.so" if android else "",
)


def execute(settings):
    command = (
        [
            *adb,
            "shell",
            "cd "
            + shlex.quote(remote)
            + " && /system/bin/timeout -s KILL 120 env -u GW_DOMAIN_MODE "
            + shlex.join([k + "=" + v for k, v in settings.items()] + native),
        ]
        if android
        else native
    )
    return subprocess.run(
        command,
        env={**environment, **settings},
        cwd=build,
        capture_output=True,
        text=True,
        timeout=130,
        check=False,
    )


if args.zstd_roundtrip:
    from zstd_roundtrip import benchmark

    benchmark(
        args,
        manifest,
        evidence,
        env,
        execute,
        adb=adb,
        remote=remote,
        payload=payload,
    )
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
        or rows[0]["bionic_passthrough"] != android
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
            "execution": "android-shell" if android else "desktop-linux",
            "results": results,
            "production_ready": False,
        },
        indent=2,
    )
    + "\n"
)
print(evidence)
