"""Assemble the installed borrowed JNI SDK and an embedded HotSpot test APK."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CORE = ROOT / "core"
JRE_FIXTURE = CORE / "tests/arm64-carrier/embedded-hotspot"
sys.path.insert(0, str(JRE_FIXTURE))
sys.path.insert(0, str(CORE / "tests/embedded-jni"))
from apk_build import create_header, package, run, stage_jre
from artifact import JAR_SHA, NATIVES, ZSTD_1_5_7_4_SHA, stage_codecs
from jre import BAMBOO_JRES, DEFAULT_JRE, bamboo_layout, profile_for


def bamboo_profile(path, abi):
    """Use a separately supplied BambooJDK build manifest, never hashes from the test device."""
    spec = json.loads(path.read_text())
    major = spec["major"]
    if (spec["abi"], spec["guest_loader"]) != (abi, 1) or major not in (8, 17, 21, 25):
        raise ValueError("Expected a supported BambooJDK Guest loader for " + abi)
    # The native loader supplies the method descriptor. Only an external
    # adapter needs a reviewed libjava family (including the 17u backport).
    if not spec.get("guest_runtime") and (major, spec.get("family")) not in (
        (8, 1), (17, 5), (21, 6), (25, 6)
    ):
        raise ValueError("Unsupported BambooJDK adapter loading family")
    for name in ("libjava", "libjvm", "classes"):
        digest = spec[name]
        if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise ValueError("Invalid BambooJDK SHA-256 for " + name)
    if "guest_stubs" in spec and (abi != "arm64-v8a" or spec["guest_stubs"] != 1):
        raise ValueError("Expected ARM64 Guest stub ABI v1")
    profile = bamboo_layout(
        f"bamboojdk-{major}-guest-{spec['libjvm'][:12]}-{abi}", abi, major,
        None if spec.get("guest_runtime") else spec["family"],
        spec["libjava"], spec["libjvm"], spec["classes"],
    )
    if "guest_runtime" in spec and (abi != "arm64-v8a" or spec["guest_runtime"] != 1):
        raise ValueError("Unsupported BambooJDK Guest runtime ABI")
    if "guest_owner" in spec and (spec["guest_owner"] != 1 or not spec.get("guest_runtime")):
        raise ValueError("Expected Guest owner v1 with runtime support")
    profile["guest_owner"] = spec.get("guest_owner", 0)
    for capability in ("guest_detach", "guest_exit", "guest_hotspot_loader", "guest_env_router",
                       "guest_inline_v5", "guest_peer_router", "guest_process_init"):
        if capability in spec and (spec[capability] != 1 or not profile["guest_owner"]):
            raise ValueError(f"Expected {capability} v1 with a VM-owned runtime")
        profile[capability] = spec.get(capability, 0)
    if "guest_tls" in spec and (
        spec["guest_tls"] != 1 or not spec.get("guest_runtime") or not spec.get("guest_stubs")
    ):
        raise ValueError("Expected ARM64 Guest TLS with runtime and wrapper support")
    profile["guest_tls"] = spec.get("guest_tls", 0)
    if "guest_inline" in spec and (
        spec["guest_inline"] != 1 or not profile["guest_tls"] or not profile["guest_hotspot_loader"]
    ):
        raise ValueError("Expected ARM64 inline wrappers with TLS and the HotSpot loader")
    profile["guest_inline"] = spec.get("guest_inline", 0)
    if profile["guest_inline_v5"] and not profile["guest_inline"]:
        raise ValueError("VM-owned Guest frames require inline entry support")
    if profile["guest_peer_router"] and not profile["guest_env_router"]:
        raise ValueError("Peer routing requires environment routing")
    if "guest_interpreter" in spec and (
        spec["guest_interpreter"] != 1 or not profile["guest_inline"]
    ):
        raise ValueError("Expected the V3 inline ABI for interpreted Guest calls")
    profile["guest_interpreter"] = spec.get("guest_interpreter", 0)
    profile["guest_runtime"] = spec.get("guest_runtime", 0)
    profile["guest_stubs"] = spec.get("guest_stubs", 0)
    return profile


def compile_java(java, tools, android, workspace, helpers, boundary_cost, sqlite):
    launcher = workspace / "launcher"
    methods = workspace / "methods"
    art = workspace / "art"
    dex = workspace / "dex"
    for directory in (launcher, methods, art, dex):
        directory.mkdir()

    probe_classes = []
    if sqlite:
        probe_classes.append(HERE / "SqliteProbe.java")
    if boundary_cost == "handles":
        run(sys.executable, HERE.parent / "scripts/gen-fixture.py", "--output", workspace)
        run(sys.executable, HERE / "gen-stack-args.py", workspace)
        probe_classes = [workspace / "java/conformance" / name for name in ("Box.java", "Child.java")]
        probe_classes.append(workspace / "StackArguments.java")
    elif boundary_cost == "bindings":
        run(sys.executable, HERE / "gen-bindings.py", workspace)
        probe_classes = [workspace / "BindingTargets.java"]

    run(
        java / "javac",
        "--release",
        "8",
        "-d",
        launcher,
        HERE / "Payload.java",
        HERE / "Codecs.java",
    )
    run(
        java / "javac",
        "--release",
        "8",
        "-cp",
        os.pathsep.join((str(launcher), str(sqlite))) if sqlite else launcher,
        "-d",
        methods,
        HERE / "NativeMethods.java",
        *([HERE / "BoundaryCost.java"] if boundary_cost else []),
        *probe_classes,
    )
    for name, classes in [("launcher", launcher), ("methods", methods)]:
        run(java / "jar", "cf", workspace / (name + ".jar"), "-C", classes, ".")
    run(
        java / "javac",
        "--release",
        "8",
        "-cp",
        f"{android}:{helpers}",
        "-d",
        art,
        JRE_FIXTURE / "RuntimeFiles.java",
        HERE / "Runner.java",
    )
    run(
        tools / "d8",
        "--min-api",
        "29",
        "--lib",
        android,
        "--output",
        dex,
        helpers,
        *sorted(art.rglob("*.class")),
    )


def stage_native(args, workspace, lib, target, profile, ndk):
    stage_jre(
        args.jre,
        lib,
        private_vm=True,
        boot_dir=Path(profile["libjava"]["path"]).parent,
    )
    manifest = json.loads((args.sdk / "domain-runtime.json").read_text())
    if (
        manifest["runtime"]["abi"] != args.abi
        or manifest["default_backend"] != "borrowed-carrier"
    ):
        raise ValueError("A matching borrowed-carrier SDK package is required")
    for name, expected in manifest["sha256"].items():
        if "/" in name:
            continue
        image = args.sdk / name
        if hashlib.sha256(image.read_bytes()).hexdigest() != expected:
            raise ValueError(f"SDK image hash mismatch: {image}")
        shutil.copyfile(image, lib / name)
    shutil.copyfile(args.sdk / "libglibc_bridge.so", lib / "libglibc_bridge.so")

    triplet = target["ndk_triplet"]
    compiler = (
        ndk / f"toolchains/llvm/prebuilt/linux-x86_64/bin/{triplet}29-clang"
    )
    flags = (
        ["-ffixed-x18", "-mtls-dialect=desc"]
        if args.abi == "arm64-v8a"
        else ["-mtls-dialect=gnu2"]
    )
    guest = lib / "libborrowed_probe.so"
    include = ndk / "toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
    shutil.copyfile(include / "jni.h", workspace / "jni.h")
    if args.jvmti_header:
        shutil.copyfile(args.jvmti_header, workspace / "jvmti.h")
    run(
        target["guest_cc"],
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fPIC",
        *flags,
        "-I" + str(workspace),
        "-shared",
        "-Wl,-z,now,-z,defs",
        *(["-DGW_TEST_BAMBOO_LOADER"] if args.bamboo_profile else []),
        HERE / "guest.c",
        "-lm",
        "-o",
        guest,
    )
    held = lib / "libborrowed_hold.so"
    shutil.copyfile(guest, held)
    if profile.get("guest_runtime") and not args.boundary_cost:
        run(compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared",
            "-Wl,-z,defs", HERE / "platform.c", "-o", lib / "libborrowed_platform.so")
    images = [guest, held]
    dtor = lib / "libborrowed_tls_dtor.so"
    parent = lib / "libborrowed_tls_parent.so"
    compile_tls = (
        target["guest_cc"],
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fPIC",
        *flags,
        "-I" + str(workspace),
        "-shared",
        "-Wl,-z,now,-z,defs",
        HERE / "tls-admission.c",
    )
    run(*compile_tls, "-o", dtor)
    run(
        *compile_tls,
        "-DGW_TLS_ADMISSION_PARENT",
        "-Wl,-rpath,$ORIGIN",
        "-L" + str(lib),
        "-l:libborrowed_tls_dtor.so",
        "-Wl,--no-as-needed",
        "-lc",
        "-o",
        parent,
    )
    images.extend([dtor, parent])
    if args.boundary_cost:
        for cc, compile_flags, name in (
            (target["guest_cc"], flags, "libboundary_guest.so"),
            (compiler, [], "libboundary_bionic.so"),
        ):
            run(
                cc,
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fPIC",
                *compile_flags,
                *(["-DGW_TEST_BOUNDARY_MATRIX"] if args.boundary_cost == "handles" else []),
                *(["-DGW_TEST_BOUNDARY_BINDINGS"] if args.boundary_cost == "bindings" else []),
                "-I" + str(workspace),
                "-shared",
                "-Wl,-z,now,-z,defs",
                "-pthread",
                HERE / "boundary-cost.c",
                "-o",
                lib / name,
            )
        images.append(lib / "libboundary_guest.so")
    snappy = args.snappy or (
        args.codecs / "snappy.jar" if args.codecs else None
    )
    if snappy:
        if hashlib.sha256(snappy.read_bytes()).hexdigest() != JAR_SHA:
            raise ValueError("Unexpected Snappy JAR")
        arch = "aarch64" if args.abi == "arm64-v8a" else "x86_64"
        with zipfile.ZipFile(snappy) as jar:
            elf = jar.read(
                f"org/xerial/snappy/native/Linux/{arch}/libsnappyjava.so"
            )
        if hashlib.sha256(elf).hexdigest() != NATIVES[arch][1]:
            raise ValueError(f"Unexpected Snappy {arch} ELF")
        (lib / "libtrial_snappy.so").write_bytes(elf)
    lz4 = args.codecs / "lz4.jar" if args.codecs else None
    zstd = args.codecs / "zstd.jar" if args.codecs else args.zstd
    if lz4 or zstd:
        stage_codecs(lz4, zstd, args.abi, lib)
    if args.zstd_debug_elf:
        image = args.zstd_debug_elf.read_bytes()
        machine = 183 if args.abi == "arm64-v8a" else 62
        if (
            image[:7] != b"\x7fELF\x02\x01\x01"
            or struct.unpack_from("<HH", image, 16) != (3, machine)
            or b"ZSTD_JNI_AUDIT" not in image
        ):
            raise ValueError(
                "Expected matching DEBUG-instrumented Zstd JNI ELF"
            )
        (lib / "libtrial_zstd.so").write_bytes(image)
    if args.sqlite:
        arch = "aarch64" if args.abi == "arm64-v8a" else "x86_64"
        with zipfile.ZipFile(args.sqlite) as jar:
            image = jar.read(f"org/sqlite/native/Linux/{arch}/libsqlitejdbc.so")
        (lib / "libtrial_sqlite.so").write_bytes(image)
    images.extend(sorted(lib.glob("libtrial_*.so")))

    (workspace / "images.tsv").write_text(
        "".join(
            f"{hashlib.sha256(image.read_bytes()).hexdigest()}\t{image.stat().st_size}\t{image.name}\n"
            for image in images
        )
    )

    create_header(args.jre, profile, workspace / "jre-layout.h")
    if not profile.get("guest_runtime"):
        (workspace / "profile.h").write_text(
            "static const struct gw_jvm_profile_v2 profile = {\n"
            "  .abi_version = GW_JVM_PROFILE_ABI_V2, .struct_size = sizeof profile,\n"
            f"  .family = {profile['family']}, .name = {json.dumps(profile['id'])},\n"
            f"  .libjava_sha256 = {json.dumps(profile['libjava']['sha256'])},\n"
            f"  .libjvm_sha256 = {json.dumps(profile['libjvm']['sha256'])},\n"
            "};\n"
        )
    vm = ROOT / "jvm-jni/tests/same-thread"
    run(
        compiler,
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fPIC",
        "-shared",
        "-Wl,-z,defs",
        "-I" + str(args.sdk / "include"),
        "-I" + str(args.sdk / "include/internal"),
        "-I" + str(workspace),
        "-I" + str(vm),
        "-I" + str(ROOT / "jvm-jni/tests/native/harness"),
        HERE / "host.c",
        *(["-DGW_TEST_JVMTI"] if args.jvmti_header else []),
        *(["-DGW_TEST_BAMBOO_RUNTIME"] if profile.get("guest_runtime") else []),
        *(["-DGW_TEST_BAMBOO_OWNER"] if profile.get("guest_owner") else []),
        *(["-DGW_TEST_BAMBOO_DETACH"] if profile.get("guest_detach") else []),
        *(["-DGW_TEST_ENV_ROUTER"] if profile.get("guest_env_router") else []),
        *(["-DGW_TEST_BAMBOO_EXIT"] if profile.get("guest_exit") else []),
        *(["-DGW_TEST_BAMBOO_HOTSPOT_LOADER"] if profile.get("guest_hotspot_loader") else []),
        *(["-DGW_TEST_BAMBOO_INLINE"] if profile.get("guest_inline") else []),
        *(["-DGW_TEST_INLINE_V5"] if profile.get("guest_inline_v5") else []),
        *(["-DGW_TEST_PROCESS_INIT"] if profile.get("guest_process_init") else []),
        *(["-DGW_TEST_PEER_ROUTER"] if profile.get("guest_peer_router") else []),
        *(["-DGW_TEST_BAMBOO_INTERPRETER"] if profile.get("guest_interpreter") else []),
        *(["-DGW_TEST_BAMBOO_TLS"] if profile.get("guest_tls") else []),
        *(["-DGW_TEST_BAMBOO_STUBS"] if profile.get("guest_stubs") and not
          manifest["capabilities"].get("rpc_profile", False) else []),
        f"-DGW_TEST_RPC_PROFILE={int(manifest['capabilities'].get('rpc_profile', False))}",
        *(
            [
                "-DDEBUG",
                "-DGW_POINTER_AUDIT",
                "-g",
                "-fno-omit-frame-pointer",
                HERE / "pointer_audit.c",
            ]
            if args.debug_pointer_audit
            else []
        ),
        *(["-DGW_TEST_ZSTD_JNI_AUDIT"] if args.zstd_debug_elf else []),
        *(["-DGW_TEST_BOUNDARY_COST"] if args.boundary_cost else []),
        *(
            ["-DGW_TEST_BOUNDARY_" + args.boundary_cost.upper()]
            if args.boundary_cost and args.boundary_cost != "serial"
            else []
        ),
        *(
            ["-DGW_TEST_BORROWED_X18"]
            if (snappy or zstd or args.sqlite or args.boundary_cost)
            and args.abi == "arm64-v8a"
            else []
        ),
        *(
            ["-DGW_TEST_SNAPPY_SIGNAL", HERE / "snappy-signal.c"]
            if snappy and args.abi == "arm64-v8a"
            else []
        ),
        vm / "vm-start.c",
        "-L" + str(lib),
        "-lglibc_bridge",
        "-llog",
        "-ldl",
        "-o",
        lib / "libborrowed_test.so",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", choices=DEFAULT_JRE, required=True)
    runtime = parser.add_mutually_exclusive_group()
    runtime.add_argument("--artifact", choices=BAMBOO_JRES)
    runtime.add_argument("--bamboo-profile", type=Path, help="BambooJDK 8, 17, 21 or 25 .guest.json build manifest")
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--jre", type=Path, required=True)
    parser.add_argument(
        "--boundary-cost",
        nargs="?",
        const="serial",
        choices=("serial", "parallel", "switch", "stages", "data", "elements",
                 "signatures", "handles", "bindings", "zstd"),
        help="run a JNI boundary probe or measure the original Guest Zstd streams",
    )
    parser.add_argument(
        "--snappy", type=Path, help="pinned original Snappy JAR"
    )
    parser.add_argument("--sqlite", type=Path, help="pinned original Xerial sqlite-jdbc JAR")
    parser.add_argument("--zstd", type=Path, help="pinned original Zstd JAR")
    parser.add_argument(
        "--zstd-debug-elf",
        type=Path,
        help="replace the pinned 1.5.7-4 ELF in a test-only JAR and catalog",
    )
    parser.add_argument(
        "--debug-pointer-audit",
        action="store_true",
        help="use DEBUG-only guarded native buffers and pointer auditing",
    )
    parser.add_argument(
        "--codecs",
        type=Path,
        help="directory of pinned original x86_64 codec JARs",
    )
    parser.add_argument("--jvmti-header", type=Path,
                        help="probe live JNI table replacement using the matched JDK jvmti.h")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.sqlite:
        if args.boundary_cost:
            parser.error("--sqlite requires the functional run")
        if hashlib.sha256(args.sqlite.read_bytes()).hexdigest() != (
            "0cdab410947e04b6743df99cf1543267ddd107357d6f76948d145be590fd497d"
        ):
            parser.error("--sqlite requires the original sqlite-jdbc 3.41.2.2 JAR")
    if args.jvmti_header and args.boundary_cost != "handles":
        parser.error("--jvmti-header needs --boundary-cost handles")
    if args.boundary_cost == "zstd" and not args.zstd:
        parser.error("--boundary-cost zstd needs --zstd with a pinned original JAR")
    if args.boundary_cost and args.zstd_debug_elf:
        parser.error(
            "--boundary-cost and --zstd-debug-elf select different test runs"
        )
    args.out.mkdir(exist_ok=True, parents=True)

    java = Path(os.environ["JAVA_HOME"]) / "bin"
    sdk = Path(os.environ["ANDROID_HOME"])
    ndk = Path(os.environ["ANDROID_NDK_HOME"])
    tools = sdk / "build-tools/36.0.0"
    android = sdk / "platforms/android-36/android.jar"
    target = json.loads((CORE / "config/targets.json").read_text())[args.abi]
    profile = (bamboo_profile(args.bamboo_profile, args.abi) if args.bamboo_profile
               else profile_for(args.artifact or DEFAULT_JRE[args.abi]))
    if profile["abi"] != args.abi:
        parser.error("JRE artifact must match the SDK ABI")
    if args.codecs and args.abi != "x86_64":
        parser.error("Original ARM64 codec images use Android's reserved x18")
    if args.codecs and (args.snappy or args.zstd):
        parser.error("--codecs already selects the Snappy and Zstd JARs")
    if args.zstd_debug_elf and (
        not args.zstd or not args.debug_pointer_audit or args.codecs
    ):
        parser.error("--zstd-debug-elf needs --zstd and --debug-pointer-audit")
    if (
        args.zstd_debug_elf
        and hashlib.sha256(args.zstd.read_bytes()).hexdigest()
        != ZSTD_1_5_7_4_SHA
    ):
        parser.error(
            "--zstd-debug-elf requires the pinned original 1.5.7-4 JAR"
        )
    if (
        hashlib.sha256(
            (args.jre / profile["classes"]["path"]).read_bytes()
        ).hexdigest()
        != profile["classes"]["sha256"]
    ):
        raise ValueError(
            "The BambooJDK class image does not match the selected profile"
        )

    with tempfile.TemporaryDirectory(dir=args.out) as directory:
        work = Path(directory)
        lib = work / "lib"
        lib.mkdir()
        helpers = args.sdk / "glibc-bridge-helpers.jar"
        with zipfile.ZipFile(helpers) as jar:
            adapter = "dev/glibc/worker/JvmAdapter.class" in jar.namelist()
        if adapter == bool(profile.get("guest_runtime")):
            parser.error("Select android-jni SDK for guest_runtime=1, jvm-jni SDK otherwise")
        compile_java(java, tools, android, work, helpers, args.boundary_cost, args.sqlite)
        stage_native(args, work, lib, target, profile, ndk)
        assets = {
            name: work / name
            for name in ("launcher.jar", "methods.jar", "images.tsv")
        }
        assets["helpers.jar"] = helpers
        assets["glibc-libs.tsv"] = args.sdk / "glibc-libs.tsv"
        assets["private-jvm/libjvm.so"] = args.jre / profile["libjvm"]["path"]
        if args.boundary_cost:
            marker = work / "boundary-cost"
            marker.write_text("1\n")
            assets[marker.name] = marker
        if args.codecs:
            assets.update(
                (name, args.codecs / name)
                for name in ("snappy.jar", "lz4.jar", "zstd.jar")
            )
        if args.sqlite:
            assets["sqlite.jar"] = args.sqlite
        if args.snappy:
            assets["snappy.jar"] = args.snappy
        if args.zstd:
            if args.zstd_debug_elf:
                arch = "aarch64" if args.abi == "arm64-v8a" else "amd64"
                entry = f"linux/{arch}/libzstd-jni-1.5.7-4.so"
                debug_jar = work / "zstd-debug.jar"
                with (
                    zipfile.ZipFile(args.zstd) as original,
                    zipfile.ZipFile(debug_jar, "w") as output,
                ):
                    for info in original.infolist():
                        data = (
                            args.zstd_debug_elf.read_bytes()
                            if info.filename == entry
                            else original.read(info)
                        )
                        output.writestr(info, data)
                assets["zstd.jar"] = debug_jar
            else:
                assets["zstd.jar"] = args.zstd
        # Signing state stays in the test output instead of the temporary workspace.
        key = args.out / "local.jks"
        if key.exists():
            shutil.copyfile(key, work / key.name)
        apk = args.out.resolve() / "borrowed-sdk.apk"
        package(
            work,
            HERE / "AndroidManifest.xml",
            apk,
            args.jre,
            lib,
            android,
            tools,
            java,
            assets,
            abi=args.abi,
        )
        if not key.exists():
            shutil.copyfile(work / key.name, key)
    print(apk)


if __name__ == "__main__":
    main()
