"""Run the pinned native HotSpot fixture under a debug APK’s application UID."""

import argparse
import fcntl
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

from app_uid import digest_file, installed_paths, run_fixture

source = Path(__file__).resolve().parent
project = source.parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--native", type=Path, required=True)
parser.add_argument("--jre-assets", type=Path)
parser.add_argument("--jre-libs", type=Path)
parser.add_argument("--runtime", type=Path)
parser.add_argument("--gradle", type=Path)
parser.add_argument("--sdk", type=Path)
parser.add_argument("--serial")
phase = parser.add_mutually_exclusive_group()
phase.add_argument("--build-only", action="store_true")
phase.add_argument("--reuse-apk", action="store_true")
parser.add_argument("--output", type=Path)
parser.add_argument("--timeout", type=int, default=180)
parser.add_argument(
    "--jni-domain",
    action="store_true",
    help="Validate the production JNI transport fixture",
)
args = parser.parse_args()
if not args.build_only and not args.serial:
    parser.error("--serial is required unless --build-only is selected")
native = args.native.resolve()
manifest = json.loads((native / "manifest.json").read_text())
abi = manifest["abi"]
if abi != "arm64-v8a" or manifest["host_libc"] != "bionic":
    parser.error("This APK fixture requires a built Android bionic Host")
output = project / "build/tests/same-thread"
profile = manifest["jre_artifact"]
fixture = "coverage" if args.jni_domain else "hotspot"
apk = output / f"{fixture}-{abi}.apk"
identity = apk.with_suffix(".json")
package_schema = 3


build_hash = digest_file(native / "manifest.json")
if args.reuse_apk:
    if json.loads(identity.read_text()) != {
        "schema": package_schema,
        "manifest": build_hash,
        "apk": digest_file(apk),
    }:
        parser.error("Prepared APK does not match this fixture build")
else:
    if not all(
        (args.runtime, args.jre_assets, args.jre_libs, args.gradle, args.sdk)
    ):
        parser.error(
            "Building requires --runtime, --jre-assets, --jre-libs, --gradle and --sdk"
        )
    output.mkdir(parents=True, exist_ok=True)
    with (output / "package.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        runtime = args.runtime.resolve()
        libraries = output / "android-jniLibs" / abi
        if libraries.parent.exists():
            shutil.rmtree(libraries.parent)
        libraries.mkdir(parents=True)
        payload = {
            native / "host": "libdomain_host.so",
            native / "guest": "libdomain_guest.so",
            native / "probe.so": "libdomain_probe.so",
            native / "libgcc_s.so.1": "libdomain_gcc.so",
            runtime
            / manifest.get(
                "loader", "ld-linux-aarch64.so.1"
            ): "libdomain_loader.so",
            runtime / "libc.so.6": "libdomain_libc.so",
            runtime / "libm.so.6": "libdomain_libm.so",
        }
        if args.jni_domain:
            payload[native / "conformance.so"] = "libdomain_conformance.so"
        for path, name in payload.items():
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            if manifest["sha256"].get(str(path)) != digest:
                parser.error(
                    f"Payload differs from the recorded native build: {path}"
                )
            shutil.copyfile(path, libraries / name)
        for key in ("libjvm", "libjava"):
            path = args.jre_libs / Path(profile[key]["path"]).name
            if (
                hashlib.sha256(path.read_bytes()).hexdigest()
                != profile[key]["sha256"]
            ):
                parser.error(f"JRE artifact mismatch: {path}")
        for name in ("jvm", "java", "verify", "net", "nio", "zip", "jimage"):
            filename = "lib" + name + ".so"
            shutil.copyfile(args.jre_libs / filename, libraries / filename)
        assets = output / "android-assets"
        if assets.exists():
            shutil.rmtree(assets)
        (assets / "jre/lib/server").mkdir(parents=True, exist_ok=True)
        (assets / "jre/artifact.json").write_text(
            json.dumps(profile, indent=2) + "\n"
        )
        for item in ("release", "conf", "lib/modules", "lib/tzdb.dat"):
            src, dst = args.jre_assets / item, assets / "jre" / item
            if src.is_dir():
                shutil.copytree(src, dst, dirs_exist_ok=True)
            else:
                shutil.copyfile(src, dst)
        jar = native / "domain-probe.jar"
        if (
            hashlib.sha256(jar.read_bytes()).hexdigest()
            != manifest["sha256"][str(jar)]
        ):
            parser.error("Java probe differs from recorded build")
        shutil.copyfile(jar, assets / jar.name)
        environment = {**os.environ, "ANDROID_HOME": str(args.sdk.resolve())}
        subprocess.run(
            [
                str(args.gradle.resolve()),
                "-p",
                str(source / "android"),
                f"-PfixtureAbi={abi}",
                "--no-daemon",
                "--console=plain",
                "assembleDebug",
            ],
            env=environment,
            check=True,
        )
        shutil.copyfile(
            output / "android-app/outputs/apk/debug/app-debug.apk", apk
        )
        identity.write_text(
            json.dumps(
                {
                    "schema": package_schema,
                    "manifest": build_hash,
                    "apk": digest_file(apk),
                }
            )
            + "\n"
        )
if args.build_only:
    print(apk)
    raise SystemExit(0)
evidence = args.output or output / f"{fixture}-{abi}-evidence"
evidence.mkdir(parents=True, exist_ok=True)
(evidence / "summary.json").unlink(missing_ok=True)
(evidence / "native-manifest.json").write_text(
    json.dumps(manifest, indent=2) + "\n"
)
adb = ["adb", "-s", args.serial]
subprocess.run(
    [*adb, "install", "--no-incremental", "--streaming", "-r", str(apk)],
    check=True,
)
native_dir, apk_sha256 = installed_paths(adb, apk, abi)
application_uid, exit_status = run_fixture(
    adb,
    apk,
    native_dir,
    profile,
    args.timeout,
    evidence / "native-report.txt",
)

report = (evidence / "native-report.txt").read_text(errors="replace")


if args.jni_domain:
    coverage = [
        json.loads(line.removeprefix("JNI_DOMAIN_COVERAGE "))
        for line in report.splitlines()
        if line.startswith("JNI_DOMAIN_COVERAGE ")
    ]
    guests = [
        json.loads(line.removeprefix("JNI_DOMAIN_GUEST_THREADS "))
        for line in report.splitlines()
        if line.startswith("JNI_DOMAIN_GUEST_THREADS ")
    ]
    contracts = [
        json.loads(line.removeprefix("JNI_DOMAIN_CONFORMANCE "))
        for line in report.splitlines()
        if line.startswith("JNI_DOMAIN_CONFORMANCE ")
    ]
    coop = [
        json.loads(line.removeprefix("JNI_DOMAIN_VM_COOP "))
        for line in report.splitlines()
        if line.startswith("JNI_DOMAIN_VM_COOP ")
    ]
    rows = [
        json.loads(line.removeprefix("JNI_DOMAIN_RESULT "))
        for line in report.splitlines()
        if line.startswith("JNI_DOMAIN_RESULT ")
    ]
    if (
        len(rows) != 1
        or rows[0]
        != {
            "result": "PASS",
            "backend": "domain",
            "threads": 8,
            "benchmark": 0,
            "errors": 0,
        }
        or len(coverage) != 1
        or coverage[0]["apis"] != 234
        or coverage[0]["contexts"] < 48
        or contracts
        != [
            {
                "groups": 10,
                "java_threads": 96,
                "concurrent_threads": 32,
                "reentry_depth": 32,
                "monitor_increments": 960,
            }
        ]
        or len(coop) != 1
        or coop[0]["samples"] != 20
        or coop[0]["overlaps"] <= 0
        or coverage[0]["domains_created"] < 106
        or coverage[0]["domains_created"] != coverage[0]["domains_finished"]
        or coverage[0]["sr_deliveries"] <= 0
        or guests != [{"created": 32, "passed": 32}]
        or exit_status != 0
        or "WARNING in native method" in report
        or "handler modified" in report
    ):
        raise SystemExit(
            f"Production JNI application fixture failed: {evidence}"
        )
    result = {
        **rows[0],
        "execution": "android-app-uid",
        "application_uid": application_uid,
        "coverage": coverage[0],
        "guest_threads": guests[0],
        "conformance": contracts[0],
        "vm_cooperation": coop[0],
        "production_jni_paths_validated": True,
        "production_ready": False,
        "performance_measured": False,
        "apk_sha256": apk_sha256,
    }
    (evidence / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    raise SystemExit(0)
rows = [
    json.loads(line) for line in report.splitlines() if line.startswith("{")
]
vm_rows = [
    json.loads(line.removeprefix("HOTSPOT_RESULT "))
    for line in report.splitlines()
    if line.startswith("HOTSPOT_RESULT ")
]
signal_rows = [
    json.loads(line.removeprefix("SIGNAL_ROUTER "))
    for line in report.splitlines()
    if line.startswith("SIGNAL_ROUTER ")
]
if (
    len(vm_rows) != 1
    or vm_rows[0]["result"] != "PASS"
    or len(rows) != 1
    or rows[0]["result"] != "PASS"
    or rows[0]["failures"]
    or rows[0]["uid"] != application_uid
    or exit_status != 0
    or "DomainProbe::callback" not in report
    or vm_rows[0]["forwarded_faults"] <= 0
    or len(signal_rows) != 1
    or signal_rows[0]["restore_error"] != 0
    or "handler modified" in report
):
    raise SystemExit(f"Application probe failed; retained report: {evidence}")
result = rows[0]
result.update(
    execution="android-app-uid",
    hotspot_fixture=vm_rows[0],
    signal_router=signal_rows[0],
    full_guest_jni_bridge_validated=False,
    performance_measured=False,
    jit_callback_compiled=True,
    art_jni_validated=False,
    production_ready=False,
    apk_sha256=apk_sha256,
)
(evidence / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
print(json.dumps(result, indent=2))
