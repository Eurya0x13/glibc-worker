"""Check single-runtime lifecycle, owner-thread shutdown and terminal failures."""

import json
import os
from pathlib import Path
import shlex
import subprocess
from host_build import build

root = Path(__file__).resolve().parents[2]
out = root / "android-jni/build/lifecycle-tests"
out.mkdir(parents=True, exist_ok=True)
(out / "summary.json").unlink(missing_ok=True)
header = root / "android-jni/build/jni-include/jni.h"
if not header.is_file():
    raise SystemExit(
        "Prepare Android JNI headers with the Android integration build first"
    )
subprocess.run(
    [
        "python3",
        str(root / "android-jni/scripts/gen-jni.py"),
        "--jni-header",
        str(header),
        "--output",
        str(out / "generated"),
    ],
    check=True,
)
obj = out / "host_store.o"
build(obj)
route_object = out / "elf_route.o"
subprocess.run(
    ["python3", str(root / "scripts/build-elf-route.py"), str(route_object)],
    check=True,
)
includes = [
    "android-jni/include",
    "android-jni/src/common",
    "android-jni/src/host",
    "android-jni/src/guest",
    "android-jni/build/jni-include",
    "core/include",
    "bionic-dlopen/include",
]
sources = [
    "android-jni/tests/native/lifecycle.c",
    "android-jni/src/host/full_host.c",
    "android-jni/src/host/jni_callback.c",
    "android-jni/src/host/failure.c",
    "android-jni/src/host/references.c",
    "android-jni/src/host/bindings.c",
    "android-jni/src/host/binding_table.c",
    "android-jni/src/host/slot_allocator.c",
    "android-jni/src/host/command.c",
    "android-jni/src/host/loader_backend.c",
    "android-jni/src/host/loader_transport.c",
    "android-jni/src/host/image_policy.c",
    "bionic-dlopen/src/loader.c",
    "bionic-dlopen/src/elf_file.c",
]
ffi = shlex.split(
    subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "libffi"], text=True
    )
)
cmd = [
    os.environ.get("SANITIZER_CC", "clang"),
    "-std=gnu17",
    "-O1",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fsanitize=address,undefined",
    "-fno-omit-frame-pointer",
    "-ffunction-sections",
    "-fdata-sections",
    "-Wl,--gc-sections",
    "-Wl,--wrap=mmap",
    "-Wl,--wrap=pthread_create",
    "-Wl,--wrap=pthread_join",
    "-I" + str(out),
    *("-I" + str(root / p) for p in includes),
    *(str(root / p) for p in sources),
    str(obj),
    str(route_object),
    *ffi,
    "-ldl",
    "-pthread",
    "-o",
    str(out / "lifecycle"),
]
subprocess.run(cmd, check=True)
r = subprocess.run(
    [str(out / "lifecycle")],
    capture_output=True,
    text=True,
    timeout=60,
    env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"},
)
(out / "run.log").write_text(r.stdout + r.stderr)
if r.returncode:
    raise SystemExit("Lifecycle checks failed: " + str(out / "run.log"))
d = json.loads(r.stdout)
assert d["result"] == "PASS"
(out / "summary.json").write_text(json.dumps(d, indent=2) + "\n")
print("Production lifecycle checks: PASS")
