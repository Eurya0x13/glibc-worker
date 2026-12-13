"""Build the standalone JNI transport test fixtures."""

import argparse
import hashlib
import importlib.util
import json
import platform
import re
import shutil
import subprocess
from pathlib import Path

source = Path(__file__).resolve().parent
project = source.parents[1]
root = project.parent
core = root / "core/src/domain"
core_fixture = root / "core/tests/same-thread"
jvm = root / "jvm-jni/tests/same-thread"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--abi", choices=["arm64-v8a"], required=True)
parser.add_argument("--ndk", type=Path)
parser.add_argument("--jni-header", type=Path, help="Android JNI header for the Linux fixture")
parser.add_argument("--jdk", type=Path, required=True)
parser.add_argument("--runtime", type=Path, required=True)
parser.add_argument("--system-load", action="store_true")
parser.add_argument("--profile", action="store_true")
parser.add_argument(
    "--linux", action="store_true", help="Build a native ARM64 Linux Host"
)
parser.add_argument(
    "--jre-build",
    type=Path,
    default=root / "jvm-jni/build",
    help="JRE staging root populated by prepare-jre.py",
)
parser.add_argument("--jvm-family", type=int, choices=range(1, 7))
args = parser.parse_args()
android = not args.linux
if android and (not args.ndk or args.jni_header):
    parser.error("Android requires --ndk and uses its own JNI header")
if not android and platform.machine() != "aarch64":
    parser.error("--linux requires an ARM64 Linux host")
if not args.ndk and not args.jni_header:
    parser.error("Supply --ndk or --jni-header")
triple = "aarch64-linux-android"
out = (
    root / "jvm-jni/build/tests/system-load"
    if args.system_load
    else project / "build/tests/same-thread"
) / args.abi
if args.profile:
    out = out.with_name(out.name + "-profile")
out.mkdir(parents=True, exist_ok=True)
subprocess.run(
    [
        "python3",
        str(root / "jvm-jni/tests/scripts/gen-fixture.py"),
        "--output",
        str(out / "conformance"),
    ],
    check=True,
)
capacity_generator = source / "gen-capacity.py"
subprocess.run(
    ["python3", str(capacity_generator), "--output", str(out / "conformance")],
    check=True,
)
jni = out / "jni"
jni.mkdir(exist_ok=True)
shutil.copyfile(
    args.jni_header
    or args.ndk / "toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/jni.h",
    jni / "jni.h",
)
subprocess.run(
    [
        "python3",
        str(project / "scripts/gen-jni.py"),
        "--jni-header",
        str(jni / "jni.h"),
        "--output",
        str(out / "generated"),
    ],
    check=True,
)
spec = importlib.util.spec_from_file_location(
    "host_build", project / "tests/host_build.py"
)
helper = importlib.util.module_from_spec(spec)
spec.loader.exec_module(helper)
helper.build(out / "host_store.o", triple if android else "native")
includes = [
    jni,
    source,
    core,
    jvm,
    project / "include",
    project / "src/common",
    project / "src/host",
    project / "src/guest",
    out,
    root / "core/include",
    root / "core/src/bootstrap",
    root / "bionic-dlopen/include",
    root / "bionic-dlopen/src",
]
flags = [
    "-std=gnu17",
    "-g",
    "-fPIC",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fstack-protector-strong",
    "-DGW_DOMAIN_TEST_SIGNALS",
    "-DGW_TEST_JNI_COVERAGE",
    "-DGW_DOMAIN_JNI",
    "-DGW_DOMAIN_CHAIN",
    "-DGW_DOMAIN_SIGNALS",
    "-DGW_RPC_SPIN_NS=20000",
    f"-DGW_RPC_PROFILE={int(args.profile)}",
    *["-I" + str(p) for p in includes],
]
host_cc = (
    str(
        args.ndk
        / "toolchains/llvm/prebuilt/linux-x86_64/bin"
        / (triple + "29-clang")
    )
    if android
    else "clang"
)
guest_cc = "aarch64-linux-gnu-gcc"
guest_ffi = root / "core/build/ffi-linux" / args.abi
host_ffi = (
    root / "core/build" / ("ffi-android" if android else "ffi-linux") / args.abi
)
host_sources = [
    source / "host.c",
    jvm / "vm-start.c",
    core / "switch.S",
    core / "start.S",
    core / "signals.c",
    core / "signal-entry.S",
    core / "signal-deferred.c",
    core / "signal-stack.S",
    core / "signal-router.c",
    core / "signal-quiescence.c",
    core / "nonlocal.c",
    core / "signal-relay.c",
    core / "signal-interpose.c",
    core / "signal-bootstrap.c",
    root / "core/src/bootstrap/clone.S",
    root / "core/src/bootstrap/loader_image.c",
    root / "bionic-dlopen/src/loader.c",
    root / "bionic-dlopen/src/elf_file.c",
    *sorted((project / "src/host").glob("*.c")),
]
host_flags = ["-Wl,--export-dynamic", "-I" + str(host_ffi / "include")]
native_target = ["--target", f"{triple}.29"] if android else []
elf_object = out / "elf_route.o"
subprocess.run(
    [
        "python3",
        str(root / "scripts/build-elf-route.py"),
        str(elf_object),
        *native_target,
    ],
    check=True,
)
host_objects = [elf_object]
profile = None
if android:
    assets = args.jre_build.resolve() / "tests/android/assets/android-jre"
    libs = args.jre_build.resolve() / "tests/android/jniLibs" / args.abi
    profile = json.loads((assets / "jre-artifact.json").read_text())
    header = args.jre_build.resolve() / "native/jre-layout.h"
    if profile["abi"] != args.abi:
        parser.error("Staged JRE ABI differs from the selected target")
    if profile["major"] != 17 and profile["id"] != "angelaura-21-arm64":
        parser.error("Pinned Android JRE17 or AngelAura JRE21 required")
    for name in ["libjvm", "libjava"]:
        digest = hashlib.sha256(
            (libs / Path(profile[name]["path"]).name).read_bytes()
        ).hexdigest()
        if (
            digest != profile[name]["sha256"]
            or digest not in header.read_text()
        ):
            parser.error("JRE profile mismatch")
    shutil.copyfile(header, out / header.name)
    harness = root / "jvm-jni/tests/native/harness"
    host_sources += [
        harness / "jre_layout_spike.c",
        harness / "jre_exec_compat.c",
    ]
    host_flags += ["-fno-emulated-tls", "-I" + str(harness), "-llog"]
if args.system_load:
    flags += [
        "-DGW_EXPERIMENT_SYSTEM_LOAD",
        "-I" + str(root / "jvm-jni/include"),
        "-I" + str(root / "jvm-jni/src/native"),
    ]
    host_sources += [
        jvm / "system-load.c",
        *[
            root / "jvm-jni/src/native" / (n + ".c")
            for n in ("adapter", "vm_abi")
        ],
    ]
    subprocess.run(
        [
            "python3",
            str(root / "jvm-jni/tests/scripts/build-native.py"),
            str(out),
            *native_target,
        ],
        check=True,
    )
    host_objects.append(out / "jvm_adapter.o")
    # Use the explicitly selected artifact and its native-loading family.
    if android:
        family = profile["family"]
        java_hash = profile["libjava"]["sha256"]
        vm_hash = profile["libjvm"]["sha256"]
    else:
        if args.jvm_family is None:
            parser.error(
                "Desktop System.load requires an explicitly reviewed --jvm-family"
            )
        family = args.jvm_family
        java_hash = hashlib.sha256(
            (args.jdk / "lib/libjava.so").read_bytes()
        ).hexdigest()
        vm_hash = hashlib.sha256(
            (args.jdk / "lib/server/libjvm.so").read_bytes()
        ).hexdigest()
    profile_name = profile["id"] if android else "same-thread-explicit-desktop"
    (out / "jre-adapter-profile.h").write_text(
        f'#define GW_JVM_PROFILE_NAME "{profile_name}"\n'
        + f"#define GW_JVM_PROFILE_FAMILY {family}\n"
        + f'#define GW_JVM_LIBJAVA_SHA256 "{java_hash}"\n'
        + f'#define GW_JVM_LIBJVM_SHA256 "{vm_hash}"\n'
    )
commands = []


def compile(cc, target, files, extra, *, optimization="-O2"):
    command = [
        cc,
        optimization,
        *flags,
        *map(str, files),
        *map(str, extra),
        "-ldl",
        "-pthread",
        "-lm",
        "-o",
        str(out / target),
    ]
    commands.append(command)
    subprocess.run(command, check=True)


core_zig = out / "native-core"
subprocess.run(
    [
        "zig",
        "build",
        "--build-file",
        str(root / "core/build.zig"),
        "--prefix",
        str(core_zig),
        "--cache-dir",
        str(core_zig / "cache"),
        "--global-cache-dir",
        str(root / "core/build/zig-global-cache"),
        "-Dcpu=baseline",
        *([f"-Dtarget={triple}.29"] if android else []),
    ],
    check=True,
)

compile(
    host_cc,
    "host",
    host_sources,
    [
        *host_flags,
        *host_objects,
        core_zig / "core_runtime.o",
        core_zig / "signal_queue.o",
        out / "host_store.o",
        host_ffi / "lib/libffi.a",
    ],
)

guest_sources = [
    project / "src/guest/domain_service.c",
    project / "src/guest/full_guest.c",
    project / "src/guest/rpc.c",
    project / "src/guest/guest_loader.c",
]
guest_handoff = out / "guest_handoff.o"
helper.build(
    guest_handoff,
    "aarch64-linux-gnu",
    guest=True,
)
compile(
    guest_cc,
    "guest",
    guest_sources,
    [
        "-I" + str(guest_ffi / "include"),
        guest_handoff,
        guest_ffi / "lib/libffi.a",
    ],
    optimization="-O3",
)
compile(guest_cc, "probe.so", [source / "module.c"], ["-shared"])
compile(
    guest_cc,
    "conformance.so",
    [project / "tests/native/guest_conformance.c"],
    ["-shared", "-I" + str(out / "conformance")],
)
dependency_fixtures = []
soname_pair = args.system_load and android
if args.system_load:
    # Use the measured optimization level for the native workload in both DSOs.
    compile(
        guest_cc,
        "system-load.so",
        [jvm / "system-load-fixture.c"],
        ["-shared", "-Wl,--no-as-needed", "-lc"],
        optimization="-O3",
    )
    compile(
        guest_cc,
        "system-reject.so",
        [jvm / "system-load-fixture.c"],
        ["-shared", "-DREJECT_VERSION=JNI_ERR", "-Wl,--no-as-needed", "-lc"],
        optimization="-O3",
    )
    compile(
        host_cc,
        "system-ordinary.so",
        [jvm / "system-load-fixture.c"],
        [
            "-shared",
            *(
                ["-Wl,--no-as-needed", "-lc"]
                if android
                else ["-nostdlib", "-Wl,--as-needed"]
            ),
        ],
        optimization="-O3",
    )

    directory = out / "system-dependencies"
    dependency = "libgw_system_dependency.so"
    provider = jvm / "system-dependency.c"
    consumer = jvm / "system-dependant.c"
    dependency_fixtures.extend([provider, consumer])

    for label, value in (("a", 101), ("b", 202)):
        image = directory / label / dependency
        image.parent.mkdir(parents=True, exist_ok=True)
        compile(
            guest_cc,
            image.relative_to(out),
            [provider],
            [
                "-shared",
                f"-Wl,-soname,{dependency}",
                f"-DSYSTEM_DEPENDENCY_VALUE={value}",
            ],
        )
        dependency_fixtures.append(image)

    for label in ("a", "b", "shared"):
        shared = label == "shared"
        image = directory / label / "module.so"
        image.parent.mkdir(parents=True, exist_ok=True)
        compile(
            guest_cc,
            image.relative_to(out),
            [consumer],
            [
                "-shared",
                "-L" + str(directory / ("a" if shared else label)),
                "-lgw_system_dependency",
                "-Wl,-rpath," + ("$ORIGIN/../a" if shared else "$ORIGIN"),
                "-Wl,--no-as-needed",
                "-lc",
            ],
        )
        dependency_fixtures.append(image)

if soname_pair:
    dl_provider = args.runtime.resolve() / "libdl.so.2"
    consumer = jvm / "soname-fixture.c"
    dependency_fixtures.extend([dl_provider, consumer])
    for label, cc, library, needed in (
        ("guest", guest_cc, str(dl_provider), "libdl.so.2"),
        ("bionic", host_cc, "-ldl", "libdl.so"),
    ):
        image = out / f"soname-{label}.so"
        command = [
            cc,
            "-O2",
            "-shared",
            "-fPIC",
            "-nostdlib",
            "-I" + str(jni),
            str(consumer),
            "-Wl,-z,defs,--no-as-needed",
            library,
            "-o",
            str(image),
        ]
        commands.append(command)
        subprocess.run(command, check=True)

        dynamic = subprocess.check_output(["readelf", "-dW", image], text=True)
        if (
            re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dynamic) != [needed]
            or "(VERNEED)" in dynamic
        ):
            raise ValueError(f"Expected only unversioned {needed} in {image}")
        dependency_fixtures.append(image)

unwind = Path(
    subprocess.check_output(
        [guest_cc, "-print-file-name=libgcc_s.so.1"], text=True
    ).strip()
)
shutil.copyfile(unwind, out / "libgcc_s.so.1")
classes = out / "classes"
classes.mkdir(exist_ok=True)
java = [
    source / "JniDomainProbe.java",
    source / "DomainConformance.java",
    project / "tests/java/conformance/Module.java",
    *sorted((out / "conformance/java").rglob("*.java")),
    *sorted((project / "src/java").rglob("*.java")),
]
if args.system_load:
    java += [
        jvm / "SystemLoadProbe.java",
        jvm / "SignalPressure.java",
        root / "jvm-jni/src/java/dev/glibc/worker/JvmAdapter.java",
    ]
    isolated = out / "isolated-classes"
    isolated.mkdir(exist_ok=True)
    subprocess.run(
        [
            str(args.jdk / "bin/javac"),
            "--release",
            "8",
            "-d",
            str(isolated),
            str(jvm / "SystemLoadFixture.java"),
            str(jvm / "SystemLoadBenchmark.java"),
        ],
        check=True,
    )
    subprocess.run(
        [
            str(args.jdk / "bin/jar"),
            "cf",
            str(out / "system-fixture.jar"),
            "-C",
            str(isolated),
            ".",
        ],
        check=True,
    )
subprocess.run(
    [
        str(args.jdk / "bin/javac"),
        "--release",
        "8",
        "-d",
        str(classes),
        *map(str, java),
    ],
    check=True,
)
subprocess.run(
    [
        str(args.jdk / "bin/jar"),
        "cf",
        str(out / "domain-probe.jar"),
        "-C",
        str(classes),
        ".",
    ],
    check=True,
)
runtime = args.runtime.resolve()
loader = "ld-linux-aarch64.so.1"
files = [
    *host_sources,
    *host_objects,
    *guest_sources,
    project / "src/guest/native_plan.h",
    project / "src/guest/native_plan_cache.zig",
    source / "module.c",
    core_zig / "core_runtime.o",
    core_zig / "signal_queue.o",
    core / "signal_pending.zig",
    core / "signal_inbox.zig",
    project / "src/common/domain_transport.h",
    core / "signal-registry.inc",
    core / "signals.h",
    core / "domain.h",
    core_fixture / "adopt.h",
    jvm / "vm-start.h",
    project / "tests/native/guest_conformance.c",
    out / "conformance/fixture_generated.inc",
    out / "conformance/handoff_capacity.inc",
    capacity_generator,
    *java,
    *sorted((project / "src/common").glob("*.h")),
    project / "src/common/typed_native.inc",
    project / "include/internal/jni_bytes.h",
    *sorted((out / "generated").glob("*")),
    *sorted((root / "core/include").glob("*.h")),
    runtime / loader,
    runtime / "libc.so.6",
    runtime / "libm.so.6",
    *[
        out / p
        for p in [
            "host",
            "guest",
            "probe.so",
            "conformance.so",
            "libgcc_s.so.1",
            "domain-probe.jar",
            "host_store.o",
            "guest_handoff.o",
        ]
    ],
    Path(__file__),
]
if args.system_load:
    files += [
        jvm / "system-load-fixture.c",
        jvm / "SystemLoadFixture.java",
        jvm / "SystemLoadBenchmark.java",
        root / "jvm-jni/build.zig",
        root / "jvm-jni/src/native/adapter_internal.h",
        *sorted((root / "jvm-jni/src/native").glob("*.zig")),
        *dependency_fixtures,
        *[
            out / name
            for name in (
                "system-load.so",
                "system-reject.so",
                "system-ordinary.so",
                "system-fixture.jar",
                "jre-adapter-profile.h",
            )
        ],
    ]
files += [core / "signal-router.h", project / "src/host/domain_runtime.h"]
if android:
    files.append(source / "bootstrap-check.h")
manifest = {
    "signal_bootstrap": True,
    "system_load": args.system_load,
    "soname_pair": soname_pair,
    "abi": args.abi,
    "host_libc": "bionic" if android else "glibc",
    "default_backend": "domain",
    "runtime": str(runtime),
    "loader": loader,
    "commands": commands,
    "capabilities": {
        "native_unwind": False,
        "fixture_hooks": True,
        "rpc_profile": args.profile,
    },
    "jre_artifact": profile,
    "jre_build": str(args.jre_build.resolve()) if android else None,
    "sha256": {
        str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in files
    },
}
(out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print(out)
