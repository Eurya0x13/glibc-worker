"""Compile production command/transport code under ASan/UBSan and inject failures."""

import json
import os
from pathlib import Path
import shutil
import subprocess
from host_build import build

PROJECT = Path(__file__).resolve().parents[1]
ROOT = PROJECT.parent
out = PROJECT / "build/audit-tests"
out.mkdir(parents=True, exist_ok=True)
(out / "summary.json").unlink(missing_ok=True)
javac = shutil.which("javac")
if not javac:
    raise SystemExit("Install a desktop JDK")
jdk = Path(javac).resolve().parents[1]
binary = out / "transport"
host_store = out / "host_store.o"
build(host_store)
route_object = out / "elf_route.o"
subprocess.run(
    ["python3", str(ROOT / "scripts/build-elf-route.py"), str(route_object)],
    check=True,
)
flags = [
    os.environ.get("SANITIZER_CC", "clang"),
    "-std=gnu17",
    "-O1",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fsanitize=address,undefined",
    "-fno-omit-frame-pointer",
    "-pthread",
    "-DGW_DOMAIN_JNI=1",
    "-D_GNU_SOURCE",
    "-Wno-macro-redefined",
    *(
        "-I" + str(p)
        for p in (
            PROJECT / "src/host",
            PROJECT / "src/common",
            PROJECT / "include",
            ROOT / "core/include",
            ROOT / "core/src/bootstrap",
            ROOT / "core/src/domain",
            ROOT / "bionic-dlopen/include",
            jdk / "include",
            jdk / "include/linux",
        )
    ),
]
command = [
    *flags,
    "-Wl,--wrap=mmap",
    *(
        str(ROOT / p)
        for p in (
            "android-jni/tests/native/audit_transport_test.c",
            "android-jni/src/host/failure.c",
            "android-jni/src/host/loader_transport.c",
            "bionic-dlopen/src/loader.c",
            "bionic-dlopen/src/elf_file.c",
        )
    ),
    str(host_store),
    str(route_object),
    "-o",
    str(binary),
]
subprocess.run(command, check=True)
run = subprocess.run(
    [str(binary)],
    capture_output=True,
    text=True,
    timeout=60,
    env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"},
)
(out / "transport.log").write_text(run.stdout + run.stderr)
if run.returncode:
    raise SystemExit("Audit transport failed: " + str(out / "transport.log"))
row = json.loads(run.stdout)
assert row["result"] == "PASS"
assert row["borrowed_lookup_without_carrier"] is True

# Linker GC discards the bootstrap path. Provide its compile-time initializer
# in a test-only include directory so this audit can run with just a JDK.
admission_include = out / "borrowed-include"
(admission_include / "generated").mkdir(parents=True, exist_ok=True)
(admission_include / "generated/bootstrap-identity.inc").write_text("0\n")
admission = out / "borrowed-admission"
subprocess.run(
    [
        *flags,
        "-ffunction-sections",
        "-fdata-sections",
        "-Wl,--gc-sections,--wrap=pthread_cond_wait",
        "-I" + str(admission_include),
        str(PROJECT / "tests/native/borrowed_admission.c"),
        str(PROJECT / "src/host/domain_runtime.c"),
        str(host_store),
        "-o",
        str(admission),
    ],
    check=True,
)
run = subprocess.run(
    [str(admission)],
    capture_output=True,
    text=True,
    timeout=30,
    env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"},
)
(out / "borrowed-admission.log").write_text(run.stdout + run.stderr)
if run.returncode:
    raise SystemExit(
        "Borrowed admission failed: " + str(out / "borrowed-admission.log")
    )
admission_result = json.loads(run.stdout)
assert admission_result["result"] == "PASS"
assert admission_result["borrowed_epoch_admission"] is True
row["borrowed_epoch_admission"] = True
(out / "summary.json").write_text(json.dumps(row, indent=2) + "\n")
print("Production loader, command and borrowed admission checks: PASS")
