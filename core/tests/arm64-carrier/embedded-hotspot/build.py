"""Build a disposable ARM64 ART + Pojav HotSpot test from verified local artifacts."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

from stream_profile import stage_stream, verify_stream_apk

from apk_build import (
    ARTIFACT,
    CORE,
    HERE,
    HOT,
    ROOT,
    create_header,
    package,
    run,
    select,
    stage_jre,
)


def stage_original(stage, lib):
    router = HERE.parent / "admission/route.py"
    decision = json.loads(
        subprocess.check_output(
            [
                sys.executable,
                router,
                "--stage",
                stage,
                stage / "libtrial_lz4.so",
                "Java_net_jpountz_xxhash_XXHashJNI_XXH64BB",
            ],
            text=True,
        )
    )
    if (
        decision["decision"] != "allow_entry"
        or decision.get("profile") != "advanced-art"
    ):
        raise ValueError(
            "Requires the device-tested advanced carriers providers"
        )
    for name in ("libc", "loader", "m", "lz4"):
        name = f"libtrial_{name}.so"
        shutil.copyfile(stage / name, lib / name)


def build(out, stage, jre, stream_provider, stream_libm):
    sdk = Path(os.environ["ANDROID_HOME"])
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    java = Path(os.environ["JAVA_HOME"]) / "bin"
    android_jar = sdk / "platforms/android-36/android.jar"
    tools = sdk / "build-tools/36.0.0"
    cc = (
        ndk
        / "toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
    )
    lib = out / "lib/arm64-v8a"
    for folder in (lib, out / "art", out / "hotspot", out / "dex"):
        folder.mkdir(parents=True, exist_ok=True)

    profile = select("arm64-v8a", ARTIFACT)
    create_header(jre, profile, out / "jre-layout.h")
    if stream_provider:
        stage_stream(stream_provider, stream_libm, lib)
    else:
        stage_original(stage, lib)
    stage_jre(jre, lib)

    harness = ROOT / "jvm-jni/tests/native/harness"
    flags = ["-std=gnu17", "-g", "-O2", "-Wall", "-Wextra", "-Werror"]
    plan = out / "bootstrap-plan"
    run(
        sys.executable,
        CORE / "scripts/build-bootstrap-plan.py",
        plan,
        "--target",
        "aarch64-linux-android.29",
    )
    run(
        cc,
        *flags,
        "-fPIC",
        "-shared",
        "-I" + str(out),
        "-I" + str(HOT),
        "-I" + str(harness),
        "-I" + str(CORE / "src/bootstrap"),
        "-I" + str(CORE / "include"),
        f"-DDUAL_VM_STREAM_PROVIDER={int(stream_provider is not None)}",
        HERE / "probe.c",
        HERE / "managed-exceptions.c",
        HOT / "vm-start.c",
        harness / "jre_layout_spike.c",
        CORE / "src/bootstrap/loader_image.c",
        CORE / "src/bootstrap/clone.S",
        plan / "bootstrap_plan.o",
        "-llog",
        "-ldl",
        "-o",
        lib / "libdualvm.so",
    )
    run(
        "aarch64-linux-gnu-gcc",
        *flags,
        "-ffixed-x18",
        "-fPIE",
        "-pie",
        "-Wl,-z,now",
        HERE / "owner.c",
        "-ldl",
        "-o",
        lib / "libdual_owner.so",
    )

    run(
        java / "javac",
        "--release",
        "8",
        "-d",
        out / "hotspot",
        HERE / "Payload.java",
        HERE / "MappedFileFault.java",
        HERE / "ManagedExceptions.java",
    )
    run(java / "jar", "cf", out / "payload.jar", "-C", out / "hotspot", ".")
    run(
        java / "javac",
        "--release",
        "8",
        "-cp",
        android_jar,
        "-d",
        out / "art",
        HERE / "Probe.java",
        HERE / "RuntimeFiles.java",
        HERE / "ProbeInstrumentation.java",
        HERE / "PostVmWork.java",
        HERE / "ManagedExceptions.java",
    )
    run(java / "jar", "cf", out / "art.jar", "-C", out / "art", ".")
    run(
        tools / "d8",
        "--min-api",
        "29",
        "--lib",
        android_jar,
        "--output",
        out / "dex",
        out / "art.jar",
    )
    apk = out / "dual-vm.apk"
    package(
        out,
        HERE / "AndroidManifest.xml",
        apk,
        jre,
        lib,
        android_jar,
        tools,
        java,
        {"payload.jar": out / "payload.jar"},
    )
    if stream_provider:
        verify_stream_apk(apk)
    with apk.open("rb") as stream:
        print(f"{hashlib.file_digest(stream, 'sha256').hexdigest()}  {apk}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out", type=Path, default=CORE / "build/host-tp-dual-vm"
    )
    parser.add_argument(
        "--stage",
        type=Path,
        default=CORE / "build/host-tp-advanced-final/app/lib/arm64-v8a",
    )
    parser.add_argument(
        "--jre",
        type=Path,
        default=ROOT / ("jvm-jni/vendor/android-" + ARTIFACT),
    )
    parser.add_argument(
        "--stream-provider",
        type=Path,
        help="opt into the pinned ARM64 allocator test provider directory",
    )
    parser.add_argument(
        "--stream-libm",
        type=Path,
        default=CORE / "build/host-tp-stream-libc/libm.so.6",
    )
    args = parser.parse_args()
    build(
        args.out.resolve(),
        args.stage.resolve(),
        args.jre.resolve(),
        args.stream_provider,
        args.stream_libm,
    )
