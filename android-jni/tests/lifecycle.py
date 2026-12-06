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
    "core/src/bootstrap",
    "core/src/domain",
    "bionic-dlopen/include",
]
loader_sources = [
    "android-jni/src/host/loader_backend.c",
    "bionic-dlopen/src/loader.c",
    "bionic-dlopen/src/elf_file.c",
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
    "android-jni/src/host/loader_transport.c",
    "android-jni/src/host/image_policy.c",
    *loader_sources,
]
ffi = shlex.split(
    subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "libffi"], text=True
    )
)
test_flags = [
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
    "-Wl,--wrap=pthread_create",
    "-Wl,--wrap=pthread_join",
    "-I" + str(out),
    *("-I" + str(root / p) for p in includes),
]
test_libraries = [
    str(obj),
    str(route_object),
    *ffi,
    "-ldl",
    "-pthread",
]
cmd = [
    *test_flags,
    "-Wl,--wrap=mmap",
    "-Wl,--wrap=gw_loader_stop",
    *(str(root / p) for p in sources),
    *test_libraries,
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

retirement = ["android-jni/tests/native/retirement.c", *loader_sources]
subprocess.run(
    [
        *test_flags,
        "-DGW_DOMAIN_JNI",
        *(str(root / p) for p in retirement),
        *test_libraries,
        "-o",
        str(out / "retirement"),
    ],
    check=True,
)
d["retirement_failures"] = []
for mode in ("create-failure", "join-failure"):
    r = subprocess.run(
        [str(out / "retirement"), mode],
        check=False,
        capture_output=True,
        text=True,
        timeout=20,
        env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"},
    )
    log = out / f"retirement-{mode}.log"
    log.write_text(r.stdout + r.stderr)
    if r.returncode:
        raise SystemExit("Retirement checks failed: " + str(log))
    assert json.loads(r.stdout.splitlines()[-1]) == {
        "result": "PASS",
        "failure": mode,
    }
    d["retirement_failures"].append(mode)

(out / "summary.json").write_text(json.dumps(d, indent=2) + "\n")
print("Production lifecycle checks: PASS")
