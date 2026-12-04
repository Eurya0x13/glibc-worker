"""Build an isolated glibc with the NPTL adoption entry points."""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from context_mask import patch_context_masks
from wait_mask import patch_wait_masks
from signal_send import patch_signal_sends
from private_signals import patch_private_signals
from mask_lifecycle import patch_mask_lifecycle
from signalfd_hook import patch_signalfd
from thread_lifecycle import patch_thread_lifecycle

source = Path(__file__).resolve().parent
core = source.parent
fragments = core / "src/runtime"
dependency_patch = core / "patches/domain/0001-verify-dependency-reuse.patch"
loader_auxv = core / "src/bootstrap/loader_auxv.h"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--abi", choices=["x86_64", "arm64-v8a"], required=True)
parser.add_argument("--jobs", type=int, default=4)
args = parser.parse_args()
base = core / "build/glibc-runtime" / args.abi
root_file = base / "build-root.txt"
if not root_file.is_file():
    parser.error("Build the normal matched core runtime first")
base_source = Path(root_file.read_text().strip()) / "src"
target = json.loads((core / "config/targets.json").read_text())[args.abi]
inputs = [
    Path(__file__),
    dependency_patch,
    loader_auxv,
    fragments / "adopt-nptl.inc",
    fragments / "signal-guard.inc",
    fragments / "signal-send.h",
    fragments / "signal-send.inc",
    fragments / "signal-send-kill.c",
    fragments / "signal-mask.inc",
    fragments / "context-mask.inc",
    fragments / "context-events.h",
    fragments / "wait-mask.inc",
    fragments / "wait-mask.h",
    fragments / "signal-consume-hook.h",
    fragments / "signal-consume-hook.inc",
    fragments / "signalfd-hook.h",
    fragments / "signalfd-hook.inc",
    fragments / "signalfd-ops.h",
    fragments / "jump-hook.inc",
    fragments / "thread-create.h",
    fragments / "thread-create.inc",
    core / "scripts/context_mask.py",
    core / "scripts/wait_mask.py",
    core / "scripts/signalfd_hook.py",
    core / "scripts/signal_send.py",
    core / "scripts/private_signals.py",
    core / "scripts/mask_lifecycle.py",
    core / "scripts/thread_lifecycle.py",
    base / "patch-hashes.txt",
    base / "source-sha256.txt",
    core / "config/targets.json",
]
key = hashlib.sha256(b"".join(p.read_bytes() for p in inputs)).hexdigest()[:16]
root = core / "work" / f"same-thread-{args.abi}-{key}"
src, obj = root / "src", root / "obj"
runtime = core / "build/domain-runtime" / args.abi / key
runtime.mkdir(parents=True, exist_ok=True)
guest_prefix = "/data/data/com.termux/files/usr/glibc"


def replace(path, old, new):
    text = path.read_text()
    if text.count(old) != 1:
        raise SystemExit(f"Patch context mismatch: {path}")
    path.write_text(text.replace(old, new))


def install_shared_libraries(log):
    # Use glibc's install rules to select ABI libraries and their real names.
    # Build directories also contain internal link objects and test images.
    with tempfile.TemporaryDirectory(dir=runtime) as directory:
        install_root = Path(directory)
        subprocess.run(
            [
                "make",
                "-C",
                str(obj),
                f"-j{args.jobs}",
                "install",
                f"install_root={install_root}",
            ],
            stdout=log,
            stderr=subprocess.STDOUT,
            check=True,
        )

        libdir = install_root / guest_prefix.lstrip("/") / "lib"
        libraries = {}
        for image in sorted(libdir.glob("*.so*")):
            if image.is_symlink() or not image.is_file():
                continue
            with image.open("rb") as stream:
                if stream.read(4) != b"\x7fELF":
                    continue  # Development linker script.
            dynamic = subprocess.check_output(
                ["readelf", "-Wd", image],
                text=True,
                env={**os.environ, "LC_ALL": "C"},
            )
            match = re.search(r"\(SONAME\).*?\[([^\]]+)\]", dynamic)
            if not match:
                raise SystemExit(
                    f"Installed glibc DSO without DT_SONAME: {image}"
                )
            name = match[1]
            if not re.fullmatch(
                r"(lib|ld-linux)[A-Za-z0-9_.+-]+\.so(\.[0-9]+)*", name
            ):
                raise SystemExit(f"Unexpected glibc SONAME: {name}")
            if name in libraries:
                raise SystemExit(f"Duplicate glibc SONAME: {name}")
            libraries[name] = hashlib.sha256(image.read_bytes()).hexdigest()
            shutil.copyfile(image, runtime / name)

        shutil.copytree(libdir / "gconv", runtime / "gconv", dirs_exist_ok=True)
        return libraries


patch_command = [
    sys.executable,
    str(source / "apply-patches.py"),
    "--source",
    str(src),
]
if not (root / "patched").exists():
    if src.exists():
        shutil.rmtree(src)
    shutil.copytree(base_source, src)
    shutil.copyfile(loader_auxv, src / "elf/gw-loader-auxv.h")
    subprocess.run(
        [*patch_command, str(dependency_patch)], stdout=sys.stderr, check=True
    )

    # An independent loader considers its libc initial, but its process break
    # still belongs to the Host. Use the mmap fallback of a secondary libc.
    # https://github.com/bminor/glibc/blob/master/malloc/arena.c
    replace(
        src / "malloc/morecore.c",
        "static bool __always_fail_morecore = false;",
        "static bool __always_fail_morecore = true;",
    )
    replace(
        src / "misc/sbrk.c",
        "  if (!__libc_initial)\n",
        "  /* This libc shares the process break with the Host.  */\n",
    )
    replace(
        src / "sysdeps/unix/sysv/linux/brk.c",
        "  __curbrk = __brk_call (addr);\n",
        "  if (addr != NULL)\n"
        "    {\n"
        "      __set_errno (ENOMEM);\n"
        "      return -1;\n"
        "    }\n\n"
        "  __curbrk = __brk_call (addr);\n",
    )

    patch_private_signals(src, replace)
    create = src / "nptl/pthread_create.c"
    replace(
        create,
        "static int _Noreturn start_thread (void *arg);",
        "static void (*gw_thread_hook) (int);\n"
        "int __gw_domain_thread_hook (void (*hook) (int)) {\n"
        "  if (hook == NULL || gw_thread_hook != NULL) return EINVAL;\n"
        "  gw_thread_hook = hook; return 0;\n}\n"
        "static int _Noreturn start_thread (void *arg);",
    )
    replace(
        create,
        "  if (__glibc_unlikely (GLRO (dl_debug_mask) & DL_DEBUG_TLS))",
        "  if (gw_thread_hook) gw_thread_hook (1);\n\n"
        "  if (__glibc_unlikely (GLRO (dl_debug_mask) & DL_DEBUG_TLS))",
    )
    replace(
        create,
        "  /* Tell __pthread_kill_internal that this thread is about to exit.",
        "  if (gw_thread_hook) gw_thread_hook (0);\n\n"
        "  /* Tell __pthread_kill_internal that this thread is about to exit.",
    )
    create.write_text(create.read_text() + '\n#include "gw-adopt.inc"\n')
    shutil.copyfile(fragments / "adopt-nptl.inc", src / "nptl/gw-adopt.inc")
    versions = src / "nptl/Versions"
    text = versions.read_text()
    text = text.replace(
        "  GLIBC_PRIVATE {",
        "  GLIBC_PRIVATE {\n"
        "    __gw_domain_alloc; __gw_domain_bind;\n"
        "    __gw_domain_run; __gw_domain_finish; __gw_domain_free;\n"
        "    __gw_domain_thread_hook; __gw_domain_capabilities;",
        1,
    )
    versions.write_text(text)
    versions = src / "nptl/Versions"
    replace(
        versions,
        "__gw_domain_thread_hook; __gw_domain_capabilities;",
        "__gw_domain_thread_hook; __gw_domain_capabilities; __gw_domain_mask_bind;",
    )
    patch_signal_sends(src, fragments, replace)
    patch_mask_lifecycle(src, replace)
    patch_thread_lifecycle(src, fragments, replace)
    shutil.copyfile(
        fragments / "signal-mask.inc", src / "nptl/gw-signal-mask.inc"
    )
    shutil.copyfile(
        fragments / "context-mask.inc", src / "nptl/gw-context-mask.inc"
    )
    shutil.copyfile(
        fragments / "context-events.h", src / "include/gw-context-events.h"
    )
    shutil.copyfile(fragments / "wait-mask.inc", src / "nptl/gw-wait-mask.inc")
    shutil.copyfile(fragments / "wait-mask.h", src / "include/gw-wait-mask.h")
    shutil.copyfile(
        fragments / "signal-consume-hook.h",
        src / "include/signal-consume-hook.h",
    )
    shutil.copyfile(
        fragments / "signal-consume-hook.inc", src / "nptl/gw-consume-hook.inc"
    )
    for name in ("signalfd-hook.h", "signalfd-ops.h"):
        shutil.copyfile(fragments / name, src / "include" / ("gw-" + name))
    shutil.copyfile(
        fragments / "signalfd-hook.inc", src / "nptl/gw-signalfd-hook.inc"
    )
    replace(
        versions,
        "__gw_domain_mask_inherited; __gw_domain_signal_send_hook;",
        "__gw_domain_mask_inherited; __gw_domain_signal_send_hook;\n"
        "    __gw_domain_signal_consume_hook; __gw_domain_context_hook;\n"
        "    __gw_domain_signalfd_hook; __gw_domain_kernel_syscall;",
    )
    mask = src / "nptl/pthread_sigmask.c"
    replace(
        mask,
        "#include <shlib-compat.h>",
        '#include <shlib-compat.h>\n#include "gw-signal-mask.inc"\n'
        '#include "gw-context-mask.inc"\n#include "gw-wait-mask.inc"\n'
        '#include "gw-consume-hook.inc"\n#include "gw-signalfd-hook.inc"',
    )
    replace(
        mask,
        "  sigset_t local_newmask;",
        "  if (gw_logical_mask && *gw_mask_active)\n"
        "    return gw_domain_sigmask (how, newmask, oldmask);\n"
        "  sigset_t local_newmask;",
    )
    patch_context_masks(src)
    patch_wait_masks(src)
    patch_signalfd(src, replace)
    # Keep each libc's native register, mask and fortified restore code.
    shutil.copyfile(
        fragments / "jump-hook.inc", src / "setjmp/gw-jump-hook.inc"
    )
    replace(
        src / "setjmp/sigjmp.c",
        "#include <signal.h>",
        '#include <signal.h>\n#include <errno.h>\n#include "gw-jump-hook.inc"',
    )
    replace(
        src / "setjmp/sigjmp.c",
        "  return 0;",
        "  __gw_domain_jump_event (env, 0, 0);\n  return 0;",
    )
    replace(
        src / "setjmp/longjmp.c",
        "#include <signal.h>",
        "#include <signal.h>\n#include <pthreadP.h>\n"
        "#include <jmpbuf-unwind.h>\n#include <gw-signalfd-ops.h>\n"
        "extern void __gw_domain_jump_event (void *, int, int) attribute_hidden;",
    )
    replace(
        src / "setjmp/longjmp.c",
        "  /* Perform any cleanups needed by the frames being unwound.  */",
        "#ifdef GW_DOMAIN_CHECKED_JUMP\n"
        "  __gw_domain_jump_event (env, val, 2);\n"
        "#else\n  __gw_domain_jump_event (env, val, 1);\n#endif\n"
        "  __gw_domain_descriptor_unwind (_jmpbuf_sp (env[0].__jmpbuf),\n"
        "      (uintptr_t) THREAD_SELF->stackblock + THREAD_SELF->stackblock_size);\n"
        "  /* Perform any cleanups needed by the frames being unwound.  */",
    )
    replace(
        src / "debug/longjmp_chk.c",
        "#include <setjmp/longjmp.c>",
        "#define GW_DOMAIN_CHECKED_JUMP 1\n#include <setjmp/longjmp.c>",
    )
    with (src / "setjmp/Versions").open("a") as stream:
        stream.write(
            "\nlibc {\n  GLIBC_PRIVATE {\n    __gw_domain_jump_hook;\n  }\n}\n"
        )
    versions = src / "signal/Versions"
    replace(
        versions,
        "  GLIBC_PRIVATE {",
        "  GLIBC_PRIVATE {\n    __gw_domain_reserve_signals; __gw_domain_sigaction_hook;",
    )
    shutil.copyfile(
        fragments / "signal-guard.inc", src / "signal/gw-signal-guard.inc"
    )
    action = src / "sysdeps/unix/sysv/linux/libc_sigaction.c"
    replace(
        action,
        "#include <errno.h>",
        "#include <errno.h>\n#include <signal.h>\n#include <gw-signal-guard.inc>",
    )
    replace(
        action,
        "  int result;",
        "  if (gw_guest_sigaction)\n"
        "    {\n"
        "      int handled = 0;\n"
        "      int status = gw_guest_sigaction (sig, act, oact, &handled);\n"
        "      if (handled) return status;\n"
        "    }\n"
        "  if (gw_signal_is_host_owned (sig))\n"
        "    {\n"
        "      __set_errno (EBUSY);\n"
        "      return -1;\n"
        "    }\n"
        "  int result;",
    )
    attributes = src / "sysdeps/nptl/internaltypes.h"
    attributes.write_text(
        attributes.read_text() + "\n#define ATTR_FLAG_GW_DOMAIN 0x40000000\n"
    )
    replace(
        src / "nptl/pthread_cancel.c",
        "  volatile struct pthread *pd = (volatile struct pthread *) th;",
        "  volatile struct pthread *pd = (volatile struct pthread *) th;\n"
        "  if (pd->flags & ATTR_FLAG_GW_DOMAIN)\n    return ENOTSUP;",
    )
    replace(
        src / "nptl/pthread_setcancelstate.c",
        "  self = THREAD_SELF;",
        "  self = THREAD_SELF;\n"
        "  if ((self->flags & ATTR_FLAG_GW_DOMAIN) && state == PTHREAD_CANCEL_ENABLE)\n"
        "    return ENOTSUP;",
    )
    replace(
        src / "nptl/nptl_setxid.c",
        "  xidcmd = cmdp;",
        "  list_t *domain_node;\n"
        "  list_for_each (domain_node, &GL (dl_stack_user))\n"
        "    {\n"
        "      struct pthread *domain = list_entry (domain_node, struct pthread, list);\n"
        "      if (domain->flags & ATTR_FLAG_GW_DOMAIN)\n"
        "        {\n"
        "          lll_unlock (GL (dl_stack_cache_lock), LLL_PRIVATE);\n"
        "          __set_errno (ENOTSUP);\n"
        "          return -1;\n"
        "        }\n"
        "    }\n"
        "  xidcmd = cmdp;",
    )
    (root / "patched").touch()
else:
    subprocess.run(
        [*patch_command, "--verify-only", str(dependency_patch)],
        stdout=sys.stderr,
        check=True,
    )

obj.mkdir(parents=True, exist_ok=True)
environment = {
    **os.environ,
    "CC": target["guest_cc"],
    "CXX": target["guest_cc"].removesuffix("gcc") + "g++",
}
if not (obj / "Makefile").exists():
    command = [
        str(src / "configure"),
        "--build="
        + subprocess.check_output(["gcc", "-dumpmachine"], text=True).strip(),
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
    ]
    if args.abi == "x86_64":
        command.append("--enable-cet")
    with (runtime / "configure.log").open("w") as log:
        subprocess.run(
            command,
            cwd=obj,
            env=environment,
            stdout=log,
            stderr=subprocess.STDOUT,
            check=True,
        )
with (runtime / "build.log").open("w") as log:
    subprocess.run(
        ["make", "-C", str(obj), f"-j{args.jobs}"],
        stdout=log,
        stderr=subprocess.STDOUT,
        check=True,
    )
with (runtime / "install.log").open("w") as log:
    libraries = install_shared_libraries(log)

required = {
    target["loader"],
    "libc.so.6",
    "libm.so.6",
    "libpthread.so.0",
    "libdl.so.2",
    "librt.so.1",
    "libresolv.so.2",
    "libmvec.so.1",
    "libanl.so.1",
    "libutil.so.1",
}
if missing := required - libraries.keys():
    raise SystemExit(
        f"Missing installed glibc runtime libraries: {sorted(missing)}"
    )

(runtime / "build-root.txt").write_text(str(root) + "\n")
(runtime / "manifest.json").write_text(
    json.dumps(
        {
            "base": str(base),
            "abi": args.abi,
            "key": key,
            "domain_abi": 1,
            "libraries": libraries,
            "capabilities": [
                "adopted-carriers",
                "mmap-backed-embedded-heap",
                "guest-dependency-reuse-check",
                "host-signal-reservation",
                "reserved-signal-masks",
                "context-signal-masks",
                "reserved-signal-waits",
                "guest-sigaction-hook",
                "guest-native-jump-hook",
                "optional-guest-signal-send-v1",
                "private-nptl-signals-63-64",
                "logical-mask-inheritance-and-notify-v1",
                "pre-clone-recipient-admission-v1",
                "optional-logical-consuming-waits-v1",
                "optional-native-context-events-v3",
                "optional-guest-signalfd-v4",
            ],
            "sha256": {
                str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in inputs
            },
        },
        indent=2,
    )
    + "\n"
)
print(runtime)
