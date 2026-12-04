"""Build the disposable ART + HotSpot Snappy loader test for Android ARM64."""

import argparse
import hashlib
import json
import os
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path

import artifact

HERE = Path(__file__).resolve().parent
DUAL = HERE.parent / "embedded-hotspot"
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
from jre import BAMBOO_ID, JRE_NAMES, profile_for
from stream_profile import IMAGES, LIBM_PACKAGED

ABI = "arm64-v8a"
JVM = ROOT / "jvm-jni"
HARNESS = JVM / "tests/native/harness"
SDK_PROJECTS = {
    "jvm-jni": "libgw_jvm_jni.so",
    "android-jni": "libgw_android_jni.so",
    "bionic-dlopen": "libgw_dlopen.so",
}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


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
    flags = ["-std=gnu17", "-O2", "-ffixed-x18", "-Wall", "-Wextra", "-Werror"]
    bootstrap = CORE / "src/bootstrap"
    domain = CORE / "src/domain"
    guest = ROOT / "android-jni/src/guest"
    includes = [
        core_sdk / "include/glibc-worker/core",
        work,
        HOT,
        HARNESS,
        bootstrap,
        CORE / "include",
        CORE / "tests",
        JVM / "include",
        ROOT / "bionic-dlopen/include",
        ROOT / "android-jni/include",
        ROOT / "android-jni/src/host",
        ROOT / "android-jni/src/common",
    ]

    run(
        "aarch64-linux-gnu-gcc",
        *flags,
        "-fPIC",
        "-shared",
        "-Wl,-z,now",
        HERE.parent / "ie-control.c",
        "-o",
        lib / "libtrial_ie.so",
    )
    run(
        "aarch64-linux-gnu-gcc",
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
        "aarch64-linux-gnu-gcc",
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
        "aarch64-linux-gnu-gcc",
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
        "-I" + str(domain),
        "-I" + str(guest),
        "-fPIE",
        "-pie",
        HERE.parent / "snappy-art/owner.c",
        HERE / "owner-transfer.c",
        HERE / "owner-worker.c",
        HERE / "recovery" / "owner-recovery.c",
        HERE / "signals" / "signal-broker.c",
        HERE / "signals" / "guest-carrier-io.c",
        HERE / "signals" / "carrier-fault-code.S",
        domain / "guest-signal-dispatch.c",
        domain / "borrowed-signal-frame.c",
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
        CORE / "tests/host-wait-probe.c",
        HERE / "signals" / "java-signal-window.c",
        HERE / "signals" / "host-carrier-window.S",
        HERE / "signals" / "host-carrier-fault.c",
        HERE / "signals" / "carrier-fault-code.S",
        HERE / "host-worker.c",
        HERE / "vm.c",
        HERE / "guest.c",
        HERE / "host-transfer.c",
        HOT / "vm-start.c",
        HARNESS / "jre_layout_spike.c",
        bootstrap / "loader_image.c",
        bootstrap / "clone.S",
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
    out, guest_libs, snappy, jre, profile, jit_stress, worker_provider, core_sdk
):
    sdk = Path(os.environ["ANDROID_HOME"])
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    java = Path(os.environ["JAVA_HOME"]) / "bin"
    cc = (
        ndk
        / "toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
    )
    android = sdk / "platforms/android-36/android.jar"
    tools = sdk / "build-tools/36.0.0"
    out.mkdir(parents=True, exist_ok=True)
    (out / "dex").mkdir(exist_ok=True)
    apk = out / "embeddedload.apk"
    modules = jre / "lib/modules"
    private_vm = profile["startup"] == "public-layout"
    if digest(modules) != profile["modules_sha256"]:
        raise ValueError(
            "JRE modules do not match the reviewed unload monitor protocol"
        )

    # A fresh native staging directory prevents accidental packaging of
    # unrelated inputs from older experiments. Keep the signing key in out.
    with tempfile.TemporaryDirectory(dir=out) as staging:
        work = Path(staging)
        lib = work / "lib"
        lib.mkdir()
        create_header(jre, profile, work / "jre-layout.h")
        stage_jre(jre, lib, private_vm=private_vm)
        stage_guest(guest_libs, lib, worker_provider)
        payload = artifact.prepare(snappy, work, java.parent)
        shutil.copyfile(
            work / "aarch64/libsnappyjava.so", lib / "libtrial_snappy.so"
        )
        for project, name in SDK_PROJECTS.items():
            shutil.copyfile(
                ROOT / project / "build" / ABI / "install/lib" / name,
                lib / name,
            )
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
            JVM
            / "build"
            / ABI
            / "install/share/glibc-worker/jvm-jni/jvm-jni-helpers.jar"
        )
        assets = {
            "payload.jar": payload,
            "snappy.jar": snappy,
            "helpers.jar": helpers,
            "android-helpers.jar": ROOT
            / "android-jni/build"
            / ABI
            / "install/share/glibc-worker/android-jni/android-jni-helpers.jar",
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
        )
        inputs = {"assets/" + name: path for name, path in assets.items()}
        inputs["assets/jre/lib/modules"] = modules
        inputs.update(
            {f"lib/{ABI}/{path.name}": path for path in lib.glob("*.so")}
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
                sums["lib/arm64-v8a/libtrial_snappy.so"]
                != artifact.NATIVES["aarch64"][1]
            ):
                raise ValueError("Packaged Snappy DSO mismatch")
        (out / "inputs.json").write_text(
            json.dumps(sums, indent=2, sort_keys=True) + "\n"
        )
    print(f"{digest(apk)}  {apk}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out", type=Path, default=CORE / "build/embedded-snappy-load"
    )
    parser.add_argument(
        "--guest-libs",
        type=Path,
        default=CORE / "build/host-tp-dual-vm-stream/lib/arm64-v8a",
    )
    parser.add_argument(
        "--worker-provider",
        type=Path,
        help="Reviewed --carrier-compat images from the GNU worker build",
    )
    parser.add_argument(
        "--core-sdk", type=Path, default=CORE / "build" / ABI / "install"
    )
    parser.add_argument(
        "--snappy", type=Path, default=JVM / "vendor/snappy-java-1.1.10.12.jar"
    )
    parser.add_argument(
        "--artifact",
        choices=JRE_NAMES,
        default=BAMBOO_ID,
        help="Reviewed ARM64 JRE artifact (default: BambooJDK 17)",
    )
    parser.add_argument("--jre", type=Path)
    parser.add_argument("--jit-stress", action="store_true")
    args = parser.parse_args()
    home = args.jre or (JVM / "vendor" / f"android-{args.artifact}")
    if not home.is_dir():
        parser.error(f"Extract {args.artifact} into {home} or pass --jre.")
    build(
        args.out.resolve(),
        args.guest_libs.resolve(),
        args.snappy.resolve(),
        home.resolve(),
        profile_for(args.artifact),
        args.jit_stress,
        args.worker_provider,
        args.core_sdk.resolve(),
    )
