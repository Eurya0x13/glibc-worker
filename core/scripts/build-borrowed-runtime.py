"""Build a borrowed-carrier glibc from a matching domain build."""

import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path

from borrowed_runtime import (
    allocator,
    dynamic_tls,
    lifetime,
    locale,
    mutex,
    x86_64,
)
from borrowed_runtime.retirement import patch_retirement
from borrowed_runtime.signal_mask import patch_signal_masks
from borrowed_runtime.threads import patch_threads
from install_runtime import EXCLUDED_SONAMES, install_shared_libraries

CORE = Path(__file__).resolve().parents[1]
FRAGMENTS = CORE / "src/runtime/borrowed"
TARGETS = json.loads((CORE / "config/targets.json").read_text())

parser = argparse.ArgumentParser()
parser.add_argument(
    "baseline", type=Path, help="domain-runtime directory with build-root.txt"
)
parser.add_argument("output", type=Path)
parser.add_argument("--abi", choices=TARGETS, default="arm64-v8a")
parser.add_argument("--jobs", type=int, default=8)
parser.add_argument(
    "--carriers-only",
    action="store_true",
    help="isolated restricted NPTL experiment",
)
parser.add_argument(
    "--advanced-carriers",
    action="store_true",
    help="include dynamic TLS preparation and carrier retirement",
)
parser.add_argument(
    "--carrier-libc",
    action="store_true",
    help="test ordinary mutexes and the C locale on advanced carriers",
)
parser.add_argument(
    "--carrier-allocator",
    action="store_true",
    help="test logical ptmalloc TLS for the fixed GNU XXH64 stream workload",
)
parser.add_argument(
    "--carrier-keys",
    action="store_true",
    help="use GNU ptmalloc for second-level pthread key storage on carriers",
)
parser.add_argument(
    "--carrier-compat",
    action="store_true",
    help="test expanded GNU thread, lock and locale support",
)
parser.add_argument(
    "--sdk-runtime",
    action="store_true",
    help="build the complete ARM64 shared runtime with x18 reserved",
)
parser.add_argument(
    "--compiler-runtime",
    type=Path,
    help="reuse libgcc and libstdc++ from build-borrowed-gcc.sh",
)
args = parser.parse_args()
target = TARGETS[args.abi]
arm64 = args.abi == "arm64-v8a"
if args.sdk_runtime and (not arm64 or not args.carrier_compat):
    parser.error("--sdk-runtime requires ARM64 and --carrier-compat")
if args.compiler_runtime and not args.sdk_runtime:
    parser.error("--compiler-runtime requires --sdk-runtime")
if not arm64 and not args.carrier_compat:
    parser.error("x86_64 requires --carrier-compat")
if args.carrier_compat:
    args.carrier_keys = True
if args.carrier_keys:
    args.carrier_allocator = True
if args.carrier_allocator:
    args.carrier_libc = True
if args.carrier_libc:
    args.advanced_carriers = True
if args.advanced_carriers:
    args.carriers_only = True
output = args.output.resolve()
src = output / "src"
obj = output / "obj"
base = Path((args.baseline / "build-root.txt").read_text().strip()) / "src"
if not (args.baseline / target["loader"]).is_file():
    parser.error(f"The domain runtime must match {args.abi}")
if src.exists():
    raise SystemExit("Choose a fresh output directory for this glibc build")
shutil.copytree(base, src, symlinks=True)
shutil.copyfile(FRAGMENTS / "slots.h", src / "include/gw-carrier-slots.h")
shutil.copyfile(args.baseline / "libm.so.6", output / "libm.so.6")
obj.mkdir(parents=True)
guest_prefix = "/data/data/com.termux/files/usr/glibc"


def replace(file, old, new):
    path = src / file
    content = path.read_text()
    if content.count(old) != 1:
        raise SystemExit(f"Unexpected glibc source in {path}")
    path.write_text(content.replace(old, new))


# Register carriers from the already running GNU owner. Slots stay pinned for
# the lifetime of the disposable test process. Native GNU threads use their TP.
fragment = (FRAGMENTS / "carrier-tp.inc").read_text()
replace(
    "nptl/Versions",
    "__gw_domain_alloc;",
    "__gw_trial_register; __gw_domain_alloc;",
)
replace(
    "nptl/pthread_self.c",
    "#include <tls.h>",
    """#include <tls.h>
#include <errno.h>
#include <internaltypes.h>
#include <stdlib.h>
"""
    + fragment
    + """
/* Expand the architecture's original THREAD_SELF with the logical GNU TP. */
#define __builtin_thread_pointer() __gw_trial_tp ()""",
)
replace(
    "csu/errno-loc.c",
    "  return &errno;",
    """#if IS_IN (libc)
  extern void *__gw_trial_tp (void) attribute_hidden;
  uintptr_t offset = (uintptr_t) &errno - (uintptr_t) __builtin_thread_pointer ();
  return (int *) ((uintptr_t) __gw_trial_tp () + offset);
#else
  return &errno;
#endif""",
)
replace(
    "include/errno.h",
    "# define __set_errno(val) (errno = (val))",
    """# if IS_IN (libc)
#  define __set_errno(val) (*__errno_location () = (val))
# else
#  define __set_errno(val) (errno = (val))
# endif""",
)
replace(
    "elf/Versions", "_dl_allocate_tls;", "__gw_trial_blocks; _dl_allocate_tls;"
)
# The Android runtime disables GNU rseq registration. Borrowed threads keep
# Bionic's physical TP, so the GNU rseq offset can read unrelated data and
# report a plausible but wrong CPU. Use glibc's existing kernel fallback.
replace(
    "sysdeps/unix/sysv/linux/sched_getcpu.c",
    """  int cpu_id = RSEQ_GETMEM_ONCE (cpu_id);
  return __glibc_likely (cpu_id >= 0) ? cpu_id : vsyscall_sched_getcpu ();""",
    "  return vsyscall_sched_getcpu ();",
)
if arm64:
    desc = (FRAGMENTS / "tlsdesc-static.inc").read_text()
    replace(
        "sysdeps/aarch64/dl-tlsdesc.S",
        "_dl_tlsdesc_return:\n\tbti\tc\n\tldr\tx0, [x0, 8]\n",
        "_dl_tlsdesc_return:\n\tbti\tc\n\tldr\tx0, [x0, 8]\n" + desc,
    )
else:
    x86_64.install(src, replace, FRAGMENTS)
if args.carriers_only:
    # Preserve the allocation/locking transition, but do not install a
    # process-wide credential handler for a workload without GNU pthreads.
    replace("nptl/gw-adopt.inc", "    late_init();", "    /* No GNU peers. */")
    if args.carrier_compat:
        patch_threads(src, replace)
        patch_signal_masks(replace, arm64=arm64)
    else:
        replace(
            "nptl/pthread_create.c",
            "  void *stackaddr = NULL;",
            "  return ENOTSUP; /* This fixture only admits Host carriers. */\n  void *stackaddr = NULL;",
        )
    replace(
        "nptl/pthread_cancel.c",
        "__pthread_cancel (pthread_t th)\n{",
        "__pthread_cancel (pthread_t th)\n{\n  return ENOTSUP;",
    )
    replace(
        "sysdeps/unix/sysv/linux/timer_create.c",
        "  {\n    clockid_t syscall_clockid",
        "  if (evp && evp->sigev_notify == SIGEV_THREAD)\n    { __set_errno (ENOTSUP); return -1; }\n  {\n    clockid_t syscall_clockid",
    )
    # Reject both branches (including glibc's early single-thread shortcut).
    with (src / "sysdeps/nptl/setxid.h").open("a") as header:
        header.write(
            "\n#undef INLINE_SETXID_SYSCALL\n"
            "#define INLINE_SETXID_SYSCALL(name, nr, args...) (__set_errno (ENOTSUP), -1)\n"
        )

if args.advanced_carriers:
    dynamic_tls.apply(src, replace, FRAGMENTS, arm64=arm64)
    lifetime.apply(src, replace, FRAGMENTS, dynamic_keys=args.carrier_keys)

if args.carrier_libc:
    locale.apply(src, replace, expanded=args.carrier_compat)
    mutex.apply(src, replace, FRAGMENTS, expanded=args.carrier_compat)

if args.carrier_allocator:
    allocator.apply(src, replace)

if args.carrier_compat:
    patch_retirement(replace)

compiler_runtime = None
guest_cc = target["guest_cc"]
if args.sdk_runtime:
    compiler_runtime = args.compiler_runtime
    if compiler_runtime is None:
        compiler_build = output / "gcc"
        with (output / "gcc.log").open("w") as log:
            subprocess.run(
                [
                    "bash",
                    CORE / "scripts/build-borrowed-gcc.sh",
                    compiler_build,
                ],
                env=dict(os.environ, GW_BUILD_JOBS=str(args.jobs)),
                stdout=log,
                stderr=subprocess.STDOUT,
                check=True,
            )
        compiler_runtime = compiler_build / "runtime"
    compiler_runtime = compiler_runtime.resolve()
    for name in (
        "libgcc.a",
        "libgcc_eh.a",
        "libgcc_s.so",
        "libgcc_s.so.1",
        "libstdc++.so.6",
    ):
        if not (compiler_runtime / name).is_file():
            parser.error(f"Incomplete borrowed compiler runtime: {name}")
    guest_cc += f" -B{compiler_runtime}/"

env = dict(
    os.environ,
    CC=guest_cc,
    CXX="aarch64-linux-gnu-g++" if arm64 else "g++",
    CFLAGS="-O2 -g -ffixed-x18" if arm64 else "-O2 -g",
)
with (output / "build.log").open("w") as log:
    for cmd in (
        [
            str(src / "configure"),
            "--build="
            + subprocess.check_output(
                ["gcc", "-dumpmachine"], text=True
            ).strip(),
            "--host=" + target["gnu_triplet"],
            "--prefix=" + guest_prefix,
            "--libdir=" + guest_prefix + "/lib",
            "--enable-bind-now",
            "--disable-multi-arch",
            "--disable-nscd",
            "--disable-profile",
            "--disable-werror",
            "--disable-default-pie",
            "--enable-stack-protector=strong",
        ],
        ["make", f"-j{args.jobs}"]
        + (["build-programs=no"] if args.sdk_runtime else ["lib"]),
    ):
        subprocess.run(
            cmd,
            cwd=obj,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            check=True,
        )

if args.sdk_runtime:
    sdk = output / "sdk-runtime"
    sdk.mkdir()
    with (output / "install.log").open("w") as log:
        libraries = install_shared_libraries(
            obj, sdk, guest_prefix, args.jobs, log, build_programs=False
        )
    base = json.loads((args.baseline / "manifest.json").read_text())
    if libraries.keys() != base["libraries"].keys() - EXCLUDED_SONAMES:
        raise SystemExit(
            "Borrowed glibc and baseline provide different SONAMEs"
        )
    base["libraries"] = libraries
    (sdk / "manifest.json").write_text(json.dumps(base, indent=2) + "\n")
    for name in ("libgcc_s.so.1", "libstdc++.so.6"):
        shutil.copyfile(compiler_runtime / name, sdk / name)

(output / "probe-profile.h").write_text(
    f"#define CARRIERS_ONLY {int(args.carriers_only)}\n"
    f"#define CARRIER_LIBC {int(args.carrier_libc)}\n"
    f"#define CARRIER_ALLOCATOR {int(args.carrier_allocator)}\n"
    f"#define CARRIER_COMPAT {int(args.carrier_compat)}\n"
)
