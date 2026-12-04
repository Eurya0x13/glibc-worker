"""Run release GNU ELF controls under the ARM64 carrier runtime."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
CORE = HERE.parents[2]
ROOT = CORE.parent
CASES = {
    "lz4": "native XXH64 digest",
    "snappy": "native JNI address decode and 257-byte direct-buffer round trip on GNU owner",
    "zstd": "native JNI direct-buffer round trip with a C buffer-address fixture",
    "sqlite": "GNU dlopen and JNI export lookup",
    "rocksdb": "native C database create, put, get and close",
}


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def command(*args, **options):
    subprocess.run([str(a) for a in args], check=True, **options)


def stage_elfs(output, sqlite, zstd, vendor):
    catalog = json.loads(
        (ROOT / "jvm-jni/tests/config/native-jars.json").read_text()
    )
    pins = {}
    for record in catalog:
        name = record["id"]
        if name not in CASES:
            continue
        jar = vendor / f"{record['name']}-{record['version']}.jar"
        if sha(jar) != record["jar_sha256"]:
            raise ValueError(f"Unexpected JAR: {jar}")
        pin = record["targets"]["arm64-v8a"]
        with zipfile.ZipFile(jar) as archive:
            (output / f"{name}.so").write_bytes(archive.read(pin["resource"]))
        pins[name] = pin["sha256"]

    inventory = json.loads((HERE / "../elf/inventory.json").read_text())
    for name, artifact, match in (
        ("sqlite", sqlite, "libsqlitejdbc.so"),
        ("zstd", zstd, "libzstd-jni-1.5.7-6.so"),
    ):
        (entry,) = [
            row for row in inventory["images"] if row["name"].endswith(match)
        ]
        pins[name] = entry["sha256"]
        shutil.copyfile(artifact, output / f"{name}.so")
    for name in CASES:
        if sha(output / f"{name}.so") != pins[name]:
            raise ValueError(f"Unexpected ARM64 image for {name}")


def build(args, output):
    cc, cxx = "aarch64-linux-gnu-gcc", "aarch64-linux-gnu-g++"
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    android_cc = (
        ndk
        / "toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
    )
    jdk = Path(os.environ["JAVA_HOME"])
    flags = ["-std=gnu17", "-O2", "-ffixed-x18", "-Wall", "-Wextra", "-Werror"]
    stage_elfs(output, args.sqlite, args.zstd, args.vendor)
    for name, source in {
        "libc.so.6": args.variant / "obj/libc.so",
        "ld-linux-aarch64.so.1": args.variant / "obj/elf/ld.so",
        "libm.so.6": args.variant / "libm.so.6",
        **{
            name: args.baseline / name
            for name in ("libpthread.so.0", "libdl.so.2", "librt.so.1")
        },
    }.items():
        command(
            "aarch64-linux-gnu-strip",
            "--strip-debug",
            source,
            "-o",
            output / name,
        )
    for name in ("libstdc++.so.6", "libgcc_s.so.1"):
        path = subprocess.check_output(
            [cxx, f"-print-file-name={name}"], text=True
        )
        command(
            "aarch64-linux-gnu-strip",
            "--strip-debug",
            path.strip(),
            "-o",
            output / name,
        )

    command(
        cc,
        *flags,
        "-I",
        jdk / "include",
        "-I",
        jdk / "include/linux",
        "-DGW_ROCKS_LIBRARY",
        "-fPIE",
        "-pie",
        "-Wl,-z,now",
        HERE / "catalog-guest.c",
        HERE / "../elf/rockswalk.c",
        "-ldl",
        "-o",
        output / "catalog-guest",
    )
    bootstrap = CORE / "src/bootstrap"
    for compiler, name in (
        (cc, "catalog-linux"),
        (android_cc, "catalog-android"),
    ):
        command(
            compiler,
            *flags,
            "-I",
            bootstrap,
            "-I",
            CORE / "include",
            HERE / "catalog-host.c",
            bootstrap / "loader_image.c",
            bootstrap / "clone.S",
            "-o",
            output / name,
        )
    return {path.name: sha(path) for path in sorted(output.iterdir())}


def run_case(cmd, folder):
    try:
        proc = subprocess.run(
            cmd,
            cwd=folder,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=45,
        )
        return proc.returncode, proc.stdout.decode(errors="replace")
    except subprocess.TimeoutExpired as failure:
        return None, (failure.stdout or b"").decode(
            errors="replace"
        ) + "\nTIMEOUT\n"


def exercise(args, stage, platform, report):
    remote = None
    adb = ["adb", "-s", args.serial] if args.serial else []
    if platform == "android":
        remote = subprocess.check_output(
            [
                *adb,
                "shell",
                "mktemp",
                "-d",
                "/data/local/tmp/gw-catalog.XXXXXXXX",
            ],
            text=True,
        ).strip()
        if not re.fullmatch(
            r"/data/local/tmp/gw-catalog\.[A-Za-z0-9]+", remote
        ):
            raise ValueError("Unexpected remote staging directory")
    try:
        if remote:
            command(*adb, "push", str(stage) + "/.", remote)
        for case, scope in CASES.items():
            if remote:
                shell = [
                    *adb,
                    "shell",
                    f"cd {remote} && ./catalog-android {case}",
                ]
            else:
                shell = [
                    "qemu-aarch64",
                    "-L",
                    "/usr/aarch64-linux-gnu",
                    "./catalog-linux",
                    case,
                ]
            status, log = run_case(shell, stage)
            path = args.out / f"{platform}-{case}.log"
            path.write_text(log)
            ok = (
                status == 0
                and len(
                    re.findall(
                        rf"^CATALOG {case} PASS pid=\d+ host_tls=37$", log, re.M
                    )
                )
                == 1
            )
            report["cases"].append(
                {
                    "platform": platform,
                    "case": case,
                    "scope": scope,
                    "status": "PASS" if ok else "FAIL",
                    "exit_code": status,
                    "log": path.name,
                }
            )
            print(platform, case, "PASS" if ok else "FAIL", flush=True)
    finally:
        if remote:
            command(*adb, "shell", "rm", "-rf", remote)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("variant", "baseline", "sqlite", "zstd", "out"):
        parser.add_argument(
            "--" + name, type=lambda value: Path(value).resolve(), required=True
        )
    parser.add_argument("--vendor", type=Path, default=ROOT / "jvm-jni/vendor")
    parser.add_argument("--serial", help="run Android cases as well as QEMU")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out) as temp:
        stage = Path(temp)
        report = {"inputs_sha256": build(args, stage), "cases": []}
        try:
            exercise(args, stage, "qemu", report)
            if args.serial:
                exercise(args, stage, "android", report)
        finally:
            (args.out / "summary.json").write_text(
                json.dumps(report, indent=2) + "\n"
            )
    return int(any(row["status"] != "PASS" for row in report["cases"]))


if __name__ == "__main__":
    raise SystemExit(main())
