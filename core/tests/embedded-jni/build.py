"""Build the disposable ART + HotSpot Snappy loader test for Android."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

import artifact

HERE = Path(__file__).resolve().parent
DUAL = HERE.parent / "arm64-carrier/embedded-hotspot"
sys.path.insert(0, str(DUAL))
from apk_build import (
    CORE,
    HOT,
    ROOT,
    create_header,
    package,
    run,
    stage_jre,
)
from jre import DEFAULT_JRE, JRE_NAMES, profile_for
from stream_profile import IMAGES, LIBM_PACKAGED

TARGETS = json.loads((CORE / "config/targets.json").read_text())
NATIVE_ARCH = {"arm64-v8a": "aarch64", "x86_64": "x86_64"}
JVM = ROOT / "jvm-jni"
HARNESS = JVM / "tests/native/harness"
SDK_LIBRARIES = {
    "jvm-jni": ("jvm_jni", "libgw_jvm_jni.so"),
    "android-jni": ("android_jni", "libgw_android_jni.so"),
    "bionic-dlopen": ("dlopen", "libgw_dlopen.so"),
}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def stage_borrowed_runtime(source, lib, abi):
    target = TARGETS[abi]
    if (
        "#define CARRIER_COMPAT 1"
        not in (source / "probe-profile.h").read_text()
    ):
        raise ValueError("Build the GNU provider with --carrier-compat")
    gcc = subprocess.check_output(
        [target["guest_cc"], "-print-file-name=libgcc_s.so.1"], text=True
    ).strip()
    images = {
        "libtrial_libc.so": source / "obj/libc.so",
        "libtrial_loader.so": source / "obj/elf/ld.so",
        "libtrial_m.so": source / "libm.so.6",
        "libtrial_gcc.so": Path(gcc),
    }
    machine = artifact.NATIVES[NATIVE_ARCH[abi]][0]
    for name, image in images.items():
        with image.open("rb") as stream:
            header = stream.read(20)
        if header[:7] != b"\x7fELF\x02\x01\x01" or struct.unpack_from(
            "<HH", header, 16
        ) != (3, machine):
            raise ValueError(f"Wrong GNU provider architecture: {image}")
        shutil.copyfile(image, lib / name)


def stage_guest(source, lib, worker_provider):
    if worker_provider:
        # This provider comes from the verified --carrier-compat build.
        source = worker_provider
        images = {
            "libtrial_libc.so": (
                "libc.so.6",
                "2636f611e821934bc0120f2b421e34043ea1908ade414df107227280eccdc831",
            ),
            "libtrial_loader.so": (
                "ld-linux-aarch64.so.1",
                "fae3cbf3926dcb03d181135614d323d37024c20d817b7d295b09e5dbc83887ef",
            ),
            "libtrial_m.so": (
                "libm.so.6",
                "aec7ca99fddc453a6c32a66de7e5bdc31746e48984980c0ee3a7510742782120",
            ),
            "libtrial_gcc.so": (
                "libgcc_s.so.1",
                "b2b3539221f4c1731d6938bfc61fed055094e8d0a527adae10f2721b1c514536",
            ),
        }
    else:
        images = {
            "libtrial_libc.so": (
                "libtrial_libc.so",
                IMAGES["libtrial_libc.so"][1],
            ),
            "libtrial_loader.so": (
                "libtrial_loader.so",
                IMAGES["libtrial_loader.so"][1],
            ),
            "libtrial_m.so": ("libtrial_m.so", LIBM_PACKAGED),
        }

    for name, (filename, pin) in images.items():
        if digest(source / filename) != pin:
            raise ValueError(
                f"Unexpected tested GNU provider: {source / filename}"
            )
        shutil.copyfile(source / filename, lib / name)


def compile_native(work, lib, cc, jdk, profile, jit_stress, core_sdk):
    shutil.copyfile(jdk / "include/jvmti.h", work / "jvmti.h")
    fields = {
        "GW_JVM_PROFILE_NAME": json.dumps(profile["id"]),
        "GW_JVM_LIBJAVA_SHA256": json.dumps(profile["libjava"]["sha256"]),
        "GW_JVM_LIBJVM_SHA256": json.dumps(profile["libjvm"]["sha256"]),
        "GW_JVM_PROFILE_FAMILY": profile["family"],
        "GW_SNAPPY_JIT_STRESS": int(jit_stress),
    }
    (work / "jre-adapter-profile.h").write_text(
        "".join(f"#define {k} {v}\n" for k, v in fields.items())
    )
    bootstrap = CORE / "src/bootstrap"
    domain = CORE / "src/domain"
    guest = ROOT / "android-jni/src/guest"
    abi = profile["abi"]
    guest_cc = TARGETS[abi]["guest_cc"]
    flags = [
        "-std=gnu17",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(HERE),
        "-I" + str(core_sdk / "include/glibc-worker/core"),
        "-I" + str(domain),
        "-I" + str(CORE / "src/runtime"),
    ]
    if abi == "arm64-v8a":
        flags.append("-ffixed-x18")
    includes = [
        work,
        HOT,
        HERE,
        HARNESS,
        bootstrap,
        domain,
        CORE / "src/runtime",
        CORE / "include",
        CORE / "tests",
        JVM / "include",
        ROOT / "bionic-dlopen/include",
        ROOT / "android-jni/include",
        ROOT / "android-jni/src/host",
        ROOT / "android-jni/src/common",
    ]

    run(
        guest_cc,
        *flags,
        "-fPIC",
        "-shared",
        "-Wl,-z,now",
        HERE.parent / "arm64-carrier/ie-control.c",
        "-o",
        lib / "libtrial_ie.so",
    )
    traditional, descriptor = (
        ("gnu", "gnu2") if abi == "x86_64" else ("trad", "desc")
    )
    for name, dialect, words in (
        ("gd", traditional, 4096),
        ("static", descriptor, 1),
        ("dynamic", descriptor, 4096),
    ):
        run(
            guest_cc,
            *flags,
            "-fPIC",
            "-shared",
            "-Wl,-z,now",
            f"-mtls-dialect={dialect}",
            f"-DGW_TLS_WORDS={words}",
            HERE / "tls-cell.c",
            "-o",
            lib / f"libtrial_tls_{name}.so",
        )
    run(
        guest_cc,
        *flags,
        "-fPIC",
        "-shared",
        "-pthread",
        "-Wl,-z,defs,-z,now",
        HERE / "worker-image.c",
        HERE / "worker-window.S",
        "-o",
        lib / "libtrial_worker.so",
    )
    run(
        guest_cc,
        *flags,
        "-U_FORTIFY_SOURCE",
        "-D_FORTIFY_SOURCE=2",
        "-I" + str(jdk / "include"),
        "-I" + str(jdk / "include/linux"),
        "-fPIC",
        "-shared",
        "-Wl,-z,defs,-z,now",
        HERE / "recovery" / "recovery-module.c",
        "-o",
        lib / "libtrial_recovery.so",
    )
    # The borrowed carrier has no GNU pthread cancellation unwind path.
    run(
        guest_cc,
        *flags,
        "-DGW_SNAPPY_OWNER",
        "-DGW_BORROWED_CARRIER",
        "-D_GNU_SOURCE=",
        "-include",
        domain / "guest-kernel-syscall.h",
        "-DGW_DOMAIN_NONLOCAL",
        "-I" + str(jdk / "include"),
        "-I" + str(jdk / "include/linux"),
        "-I" + str(CORE / "include"),
        "-I" + str(CORE / "tests"),
        "-I" + str(CORE / "src/runtime"),
        "-I" + str(HERE),
        "-I" + str(domain),
        "-I" + str(guest),
        "-fPIE",
        "-pie",
        HERE / "owner.c",
        HERE / "owner-transfer.c",
        HERE / "owner-worker.c",
        HERE / "recovery" / "owner-recovery.c",
        HERE / "signals" / "carrier-signals.c",
        HERE / "signals" / "guest-carrier-io.c",
        HERE / "signals" / "carrier-fault-code.S",
        domain / "guest-signal-dispatch.c",
        domain / "borrowed-signal-frame.c",
        domain / "borrowed-signal-broker.c",
        domain / "borrowed-recovery.c",
        core_sdk
        / "include/glibc-worker/core/internal/borrowed-carrier-owner.c",
        domain / "guest-signal-io.c",
        domain / "guest-descriptor-syscall.c",
        domain / "guest-signalfd.c",
        domain / "guest-ready.c",
        domain / "guest-epoll.c",
        domain / "guest-fd-lease.c",
        domain / "signal-user-copy.c",
        domain / "signal-consuming.c",
        domain / "signal-actions.c",
        domain / "signal-inbox.c",
        domain / "signal-pending.c",
        domain / "signal-targets.c",
        domain / "signal-stack.S",
        "-Wl,-z,now",
        "-ldl",
        "-o",
        lib / "libtrial_service.so",
    )
    run(
        cc,
        *flags,
        "-fPIC",
        "-shared",
        "-Wl,-z,defs",
        *[f"-I{i}" for i in includes],
        HERE / "host.c",
        HERE / "signals" / "host-carrier-signal.c",
        HERE / "signals" / "host-carrier-compat.c",
        HERE / "signals" / "host-carrier-io.c",
        HERE / "signals" / "host-private-wait.c",
        HERE / "recovery" / "managed-recovery.c",
        ROOT / "android-jni/src/host/recovery-resources.c",
        CORE / "tests/host-wait-probe.c",
        HERE / "signals" / "java-signal-window.c",
        HERE / "signals" / "host-carrier-window.S",
        HERE / "signals" / "host-carrier-fault.c",
        HERE / "signals" / "carrier-fault-code.S",
        HERE / "host-worker.c",
        HERE / "vm.c",
        HERE / "guest.c",
        HERE / "release-codecs.c",
        HERE / "host-transfer.c",
        HOT / "vm-start.c",
        HARNESS / "jre_layout_spike.c",
        f"-L{lib}",
        "-lgw_jvm_jni",
        "-lgw_android_jni",
        "-lgw_dlopen",
        "-Wl,--exclude-libs,ALL,--start-group",
        core_sdk / "lib/libglibc_worker_signal_interpose.a",
        core_sdk / "lib/libglibc_worker_domains.a",
        core_sdk / "lib/libglibc_worker_core.a",
        "-Wl,--end-group",
        "-ldl",
        "-llog",
        "-o",
        lib / "libembeddedload.so",
    )


def build(
    out,
    guest_libs,
    snappy,
    lz4,
    zstd,
    guest_pthread,
    jre,
    profile,
    jit_stress,
    worker_provider,
    borrowed_runtime,
    core_sdk,
    sdk_prefixes,
):
    sdk = Path(os.environ["ANDROID_HOME"])
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    java = Path(os.environ["JAVA_HOME"]) / "bin"
    abi = profile["abi"]
    triplet = TARGETS[abi]["ndk_triplet"]
    prefixes = {
        project: sdk_prefixes / prefix
        if sdk_prefixes
        else ROOT / project / "build" / abi / "install"
        for project, (prefix, _) in SDK_LIBRARIES.items()
    }
    cc = ndk / f"toolchains/llvm/prebuilt/linux-x86_64/bin/{triplet}29-clang"
    android = sdk / "platforms/android-36/android.jar"
    tools = sdk / "build-tools/36.0.0"
    out.mkdir(parents=True, exist_ok=True)
    (out / "dex").mkdir(exist_ok=True)
    apk = out / "embeddedload.apk"
    class_image = jre / profile["classes"]["path"]
    private_vm = profile["startup"] == "public-layout"
    if digest(class_image) != profile["classes"]["sha256"]:
        raise ValueError(
            "JRE class image does not match the reviewed unload protocol"
        )

    # A fresh native staging directory prevents accidental packaging of
    # unrelated inputs from older experiments. Keep the signing key in out.
    with tempfile.TemporaryDirectory(dir=out) as staging:
        work = Path(staging)
        lib = work / "lib"
        lib.mkdir()
        create_header(jre, profile, work / "jre-layout.h")
        stage_jre(
            jre,
            lib,
            private_vm=private_vm,
            boot_dir=Path(profile["libjava"]["path"]).parent,
        )
        if borrowed_runtime:
            stage_borrowed_runtime(borrowed_runtime, lib, abi)
        else:
            stage_guest(guest_libs, lib, worker_provider)
        payload = artifact.prepare(
            snappy,
            work,
            java.parent,
            rt_jar=class_image if profile["major"] == 8 else None,
        )
        native_arch = NATIVE_ARCH[abi]
        shutil.copyfile(
            work / native_arch / "libsnappyjava.so", lib / "libtrial_snappy.so"
        )
        artifact.stage_codecs(lz4, zstd, abi, lib)
        shutil.copyfile(guest_pthread, lib / "libtrial_pthread.so")
        for project, (_, name) in SDK_LIBRARIES.items():
            shutil.copyfile(prefixes[project] / "lib" / name, lib / name)
        compile_native(
            work, lib, cc, java.parent, profile, jit_stress, core_sdk
        )

        classes = work / "art"
        classes.mkdir()
        run(
            java / "javac",
            "--release",
            "8",
            "-cp",
            android,
            "-d",
            classes,
            DUAL / "RuntimeFiles.java",
            HERE / "Runner.java",
        )
        run(java / "jar", "cf", work / "art.jar", "-C", classes, ".")
        run(
            tools / "d8",
            "--min-api",
            "29",
            "--lib",
            android,
            "--output",
            out / "dex",
            work / "art.jar",
        )
        helpers = (
            prefixes["jvm-jni"]
            / "share/glibc-worker/jvm-jni/jvm-jni-helpers.jar"
        )
        assets = {
            "payload.jar": payload,
            "snappy.jar": snappy,
            "lz4.jar": lz4,
            "zstd.jar": zstd,
            "helpers.jar": helpers,
            "android-helpers.jar": prefixes["android-jni"]
            / "share/glibc-worker/android-jni/android-jni-helpers.jar",
        }
        # The public launcher derives the JRE tree from libjvm's real path.
        if private_vm:
            assets["private-jvm/libjvm.so"] = jre / profile["libjvm"]["path"]
        package(
            out,
            HERE / "AndroidManifest.xml",
            apk,
            jre,
            lib,
            android,
            tools,
            java,
            assets,
            abi=abi,
        )
        inputs = {"assets/" + name: path for name, path in assets.items()}
        inputs["assets/jre/" + profile["classes"]["path"]] = class_image
        inputs.update(
            {f"lib/{abi}/{path.name}": path for path in lib.glob("*.so")}
        )
        with zipfile.ZipFile(apk) as installed:
            sums = {}
            for name, path in inputs.items():
                with installed.open(name) as stream:
                    sums[name] = hashlib.file_digest(
                        stream, "sha256"
                    ).hexdigest()
                if sums[name] != digest(path):
                    raise ValueError(
                        f"Packaged file differs from input: {name}"
                    )
            if (
                sums[f"lib/{abi}/libtrial_snappy.so"]
                != artifact.NATIVES[native_arch][1]
            ):
                raise ValueError("Packaged Snappy DSO mismatch")
        (out / "inputs.json").write_text(
            json.dumps(sums, indent=2, sort_keys=True) + "\n"
        )
    print(f"{digest(apk)}  {apk}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", choices=TARGETS, default="arm64-v8a")
    parser.add_argument(
        "--out", type=Path, default=CORE / "build/embedded-snappy-load"
    )
    parser.add_argument(
        "--guest-libs",
        type=Path,
        default=CORE / "build/host-tp-dual-vm-stream/lib/arm64-v8a",
    )
    provider = parser.add_mutually_exclusive_group()
    provider.add_argument(
        "--worker-provider",
        type=Path,
        help="Reviewed --carrier-compat images from the GNU worker build",
    )
    provider.add_argument(
        "--borrowed-runtime",
        type=Path,
        help="Output of core/scripts/build-borrowed-runtime.py --carrier-compat",
    )
    parser.add_argument("--core-sdk", type=Path)
    parser.add_argument(
        "--sdk-prefixes",
        type=Path,
        help="Prefixes from the Android SDK archive",
    )
    parser.add_argument(
        "--snappy", type=Path, default=JVM / "vendor/snappy-java-1.1.10.12.jar"
    )
    parser.add_argument(
        "--lz4", type=Path, default=JVM / "vendor/lz4-java-1.8.0.jar"
    )
    parser.add_argument(
        "--zstd", type=Path, default=JVM / "vendor/zstd-jni-1.5.7-6.jar"
    )
    parser.add_argument("--guest-pthread", type=Path)
    parser.add_argument(
        "--artifact",
        choices=JRE_NAMES,
        help="Reviewed JRE artifact matching the requested ABI",
    )
    parser.add_argument("--jre", type=Path)
    parser.add_argument("--jit-stress", action="store_true")
    args = parser.parse_args()
    if args.abi == "x86_64" and not args.borrowed_runtime:
        parser.error("x86_64 requires --borrowed-runtime")
    artifact_id = args.artifact or DEFAULT_JRE.get(args.abi)
    if not artifact_id:
        parser.error("Specify a reviewed JRE with --artifact for this ABI")
    profile = profile_for(artifact_id)
    if profile["abi"] != args.abi:
        parser.error("The JRE artifact must match --abi")
    home = args.jre or (JVM / "vendor" / f"android-{artifact_id}")
    if not home.is_dir():
        parser.error(f"Extract {artifact_id} into {home} or pass --jre.")
    sdk = args.core_sdk or (
        args.sdk_prefixes / "core"
        if args.sdk_prefixes
        else CORE / "build" / args.abi / "install"
    )
    build(
        args.out.resolve(),
        args.guest_libs.resolve(),
        args.snappy.resolve(),
        args.lz4.resolve(),
        args.zstd.resolve(),
        (
            args.guest_pthread
            or JVM / "build" / args.abi / "compat/libguest_pthread.so"
        ).resolve(),
        home.resolve(),
        profile,
        args.jit_stress,
        args.worker_provider,
        args.borrowed_runtime.resolve() if args.borrowed_runtime else None,
        sdk.resolve(),
        args.sdk_prefixes.resolve() if args.sdk_prefixes else None,
    )
