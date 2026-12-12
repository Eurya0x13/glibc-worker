"""Stage installed glibc ELF images under their SONAMEs."""

import hashlib
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

# The optional glibc allocator debugger isn't a Guest runtime dependency.
EXCLUDED_SONAMES = {"libc_malloc_debug.so.0"}


def install_shared_libraries(
    obj, runtime, guest_prefix, jobs, log, *, build_programs=True
):
    # The build tree also contains private link objects and test images.
    with tempfile.TemporaryDirectory(dir=runtime) as directory:
        install_root = Path(directory)
        subprocess.run(
            [
                "make",
                "-C",
                str(obj),
                f"-j{jobs}",
                "install",
                f"install_root={install_root}",
            ]
            + ([] if build_programs else ["build-programs=no"]),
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
            if name in EXCLUDED_SONAMES:
                continue
            if name in libraries:
                raise SystemExit(f"Duplicate glibc SONAME: {name}")
            libraries[name] = hashlib.sha256(image.read_bytes()).hexdigest()
            shutil.copyfile(image, runtime / name)

        shutil.copytree(libdir / "gconv", runtime / "gconv", dirs_exist_ok=True)
        return libraries
