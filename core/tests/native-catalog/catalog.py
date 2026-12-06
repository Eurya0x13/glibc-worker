"""Run release GNU ELF controls in a host process with a native GNU owner."""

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
CORE = HERE.parents[1]
ROOT = CORE.parent
TARGETS = json.loads((CORE / "config/targets.json").read_text())
SQLITE_SHA256 = {
    "arm64-v8a": "d669b6d270d35dc8527d5193ee6de1b294bf3d07c3db0c816a8fcc24b8e1b4cf",
    "x86_64": "d0ebe6049f3b4949d7ee0e5b42d8a7e836704e83eccd0ec4e7426ffd34f6bb7f",
}
CASES = {
    "lz4": "native XXH64 digest",
    "snappy": "native JNI address decode and 257-byte direct-buffer round trip on GNU owner",
    "zstd": "native JNI direct-buffer round trip with a C buffer-address fixture",
    "sqlite": "GNU dlopen and JNI export lookup",
    "rocksdb": "native C database create, put, get and close",
}
CARRIER_CASE = "carrier-lifecycle"
FIXED_TLS_CASE = "fixed-tls"


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def command(*args, **options):
    subprocess.run([str(a) for a in args], check=True, **options)


def stage_elfs(args, output):
    config = ROOT / "jvm-jni/tests/config"
    catalog = json.loads((config / "native-jars.json").read_text())
    pins = {}
    for record in catalog:
        name = record["id"]
        if name not in CASES:
            continue
        jar = args.vendor / f"{record['name']}-{record['version']}.jar"
        if sha(jar) != record["jar_sha256"]:
            raise ValueError(f"Unexpected JAR: {jar}")
        pin = record["targets"][args.abi]
        with zipfile.ZipFile(jar) as archive:
            (output / f"{name}.so").write_bytes(archive.read(pin["resource"]))
        pins[name] = pin["sha256"]

    pins["sqlite"] = SQLITE_SHA256[args.abi]
    pins["zstd"] = json.loads((config / "targets.json").read_text())[args.abi][
        "zstd_sha256"
    ]
    shutil.copyfile(args.sqlite, output / "sqlite.so")
    shutil.copyfile(args.zstd, output / "zstd.so")
    for name in CASES:
        if sha(output / f"{name}.so") != pins[name]:
            raise ValueError(f"Unexpected {args.abi} image for {name}")


def build(args, output):
    target = TARGETS[args.abi]
    cc = target["guest_cc"]
    cxx = cc.removesuffix("gcc") + "g++"
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    tools = ndk / "toolchains/llvm/prebuilt/linux-x86_64/bin"
    android_cc = tools / f"{target['ndk_triplet']}29-clang"
    strip = tools / "llvm-strip"
    jdk = Path(os.environ["JAVA_HOME"])
    desktop_jni = ["-I", jdk / "include", "-I", jdk / "include/linux"]
    flags = ["-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror"]
    if args.abi == "arm64-v8a":
        flags.append("-ffixed-x18")

    if args.fixed_tls_sdk:
        manifest = json.loads(
            (args.fixed_tls_sdk / "domain-runtime.json").read_text()
        )
        if (
            manifest["runtime"]["abi"] != args.abi
            or manifest["default_backend"] != "borrowed-carrier"
        ):
            raise ValueError("A matching borrowed-carrier SDK is required")
        for name in (target["loader"], "libc.so.6"):
            library = args.fixed_tls_sdk / "glibc-libs" / name
            if sha(library) != manifest["sha256"][library.resolve().name]:
                raise ValueError(f"SDK image hash mismatch: {library}")
            shutil.copyfile(library, output / name)
    else:
        stage_elfs(args, output)
        stage_runtime(args, output, target, cxx, strip)

    command(
        cc,
        *flags,
        "-fPIC",
        "-shared",
        "-Wl,-z,now",
        HERE.parent / "arm64-carrier/ie-control.c",
        "-o",
        output / "fixed-tls.so",
    )
    relocations = subprocess.check_output(
        [cc.removesuffix("gcc") + "readelf", "-rW", output / "fixed-tls.so"],
        text=True,
    )
    relocation = {
        "arm64-v8a": "R_AARCH64_TLS_TPREL",
        "x86_64": "R_X86_64_TPOFF64",
    }[args.abi]
    if relocation not in relocations:
        raise ValueError(f"Missing initial-exec TLS relocation: {relocation}")

    arch = "aarch64" if args.abi == "arm64-v8a" else "x86_64"
    gnu_owner = output / "catalog-gnu-owner"
    command(
        "zig",
        "build",
        "--build-file",
        CORE / "build.zig",
        "gnu-owner",
        "--prefix",
        gnu_owner,
        "--cache-dir",
        gnu_owner / "cache",
        "--global-cache-dir",
        CORE / "build/zig-global-cache",
        f"-Dtarget={arch}-linux-gnu",
        "-Dcpu=baseline",
    )
    command(
        cc,
        *flags,
        *desktop_jni,
        "-I",
        CORE / "include",
        "-DGW_ROCKS_LIBRARY",
        "-fPIE",
        "-pie",
        "-Wl,-z,now",
        HERE / "catalog-guest.c",
        HERE / "carrier-owner.c",
        HERE / "rockswalk.c",
        gnu_owner / "lib/libglibc_worker_borrowed_owner_gnu.a",
        "-ldl",
        "-pthread",
        "-o",
        output / "catalog-guest",
    )
    shutil.rmtree(gnu_owner)
    bootstrap = CORE / "src/bootstrap"
    for compiler, name, jni in (
        (cc, "catalog-linux", desktop_jni),
        (android_cc, "catalog-android", []),
    ):
        abi = "android.29" if name == "catalog-android" else "gnu"
        core_zig = output / (name + "-core")
        command(
            "zig",
            "build",
            "--build-file",
            CORE / "build.zig",
            "--prefix",
            core_zig,
            "--cache-dir",
            core_zig / "cache",
            "--global-cache-dir",
            CORE / "build/zig-global-cache",
            f"-Dtarget={arch}-linux-{abi}",
            "-Dcpu=baseline",
        )
        command(
            compiler,
            *flags,
            f'-DGW_CATALOG_LOADER="./{target["loader"]}"',
            "-I",
            bootstrap,
            "-I",
            CORE / "include",
            *jni,
            HERE / "catalog-host.c",
            HERE / "carrier-host.c",
            bootstrap / "loader_image.c",
            bootstrap / "clone.S",
            core_zig / "core_runtime.o",
            "-pthread",
            "-o",
            output / name,
        )
        shutil.rmtree(core_zig)
    return {path.name: sha(path) for path in sorted(output.iterdir())}


def stage_runtime(args, output, target, cxx, strip):
    for name, source in {
        "libc.so.6": args.variant / "obj/libc.so",
        target["loader"]: args.variant / "obj/elf/ld.so",
        "libm.so.6": args.variant / "libm.so.6",
        **{
            name: args.baseline / name
            for name in ("libpthread.so.0", "libdl.so.2", "librt.so.1")
        },
    }.items():
        command(
            strip,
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
            strip,
            "--strip-debug",
            path.strip(),
            "-o",
            output / name,
        )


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
        cases = {} if args.fixed_tls_sdk else dict(CASES)
        cases[FIXED_TLS_CASE] = (
            "GNU owner initial-exec module and local-exec executable"
        )
        if args.carrier_lifecycle:
            cases[CARRIER_CASE] = (
                "LZ4 and Zstd admission, TLS destructor, concurrent close and readmission"
            )
        for case, scope in cases.items():
            if remote:
                shell = [
                    *adb,
                    "shell",
                    f"cd {remote} && ./catalog-android {case}",
                ]
            elif platform == "qemu":
                shell = [
                    "qemu-aarch64",
                    "-L",
                    "/usr/aarch64-linux-gnu",
                    "./catalog-linux",
                    case,
                ]
            else:
                shell = ["./catalog-linux", case]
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
            if case == CARRIER_CASE:
                ok = ok and (
                    "CARRIER_RESTART libraries=lz4,zstd cycles=4 destructors=4 "
                    "concurrent_close_busy=4" in log
                )
            if case == FIXED_TLS_CASE:
                ok = ok and bool(
                    re.search(
                        r"^FIXED_TLS owner_tid=[1-9][0-9]* ie=73 le=91$",
                        log,
                        re.M,
                    )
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
    parser.add_argument("--abi", choices=TARGETS, default="arm64-v8a")
    for name in (
        "variant",
        "baseline",
        "sqlite",
        "zstd",
        "fixed-tls-sdk",
        "out",
    ):
        parser.add_argument("--" + name, type=Path, required=name == "out")
    parser.add_argument("--vendor", type=Path, default=ROOT / "jvm-jni/vendor")
    parser.add_argument(
        "--carrier-lifecycle",
        action="store_true",
        help="exercise live carrier retirement with a --carrier-compat provider",
    )
    parser.add_argument(
        "--serial", help="also run the cases on this Android device"
    )
    args = parser.parse_args()
    catalog_inputs = (args.variant, args.baseline, args.sqlite, args.zstd)
    if args.fixed_tls_sdk:
        if any(catalog_inputs) or args.carrier_lifecycle:
            parser.error("--fixed-tls-sdk runs the fixed TLS case on its own")
    elif not all(catalog_inputs):
        parser.error(
            "supply --variant, --baseline, --sqlite and --zstd, or --fixed-tls-sdk"
        )
    args.out = args.out.resolve()
    if args.serial:
        abi = subprocess.check_output(
            [
                "adb",
                "-s",
                args.serial,
                "shell",
                "getprop",
                "ro.product.cpu.abi",
            ],
            text=True,
            timeout=10,
        ).strip()
        if abi != args.abi:
            parser.error("The selected Android device must match --abi")

    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out) as temp:
        stage = Path(temp)
        report = {
            "abi": args.abi,
            "inputs_sha256": build(args, stage),
            "cases": [],
        }
        try:
            desktop = "qemu" if args.abi == "arm64-v8a" else "linux"
            exercise(args, stage, desktop, report)
            if args.serial:
                exercise(args, stage, "android", report)
        finally:
            (args.out / "summary.json").write_text(
                json.dumps(report, indent=2) + "\n"
            )
    return int(any(row["status"] != "PASS" for row in report["cases"]))


if __name__ == "__main__":
    raise SystemExit(main())
