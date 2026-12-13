"""Stage the Guest payload and its exact GNU library names."""

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

UNWIND_IMAGE = "libguest_unwind.so"
STDCXX_IMAGE = "libguest_stdcpp.so"
STDCXX_SONAME = "libstdc++.so.6"
# Older provider manifests and incremental outputs may still include this DSO.
RETIRED_SONAME = "libc_malloc_debug.so.0"
RETIRED_IMAGE = "libguest_libc_malloc_debug_so_0.so"
SONAME = re.compile(r"(lib|ld-linux)[A-Za-z0-9_.+-]+\.so(\.[0-9]+)*")
REGISTER_X18 = re.compile(r"\b(?:x18|w18)\b")
INSTRUCTION = re.compile(r"^\s*[\da-f]+:\s+[\da-f]{8}\s+(.*)")
FUNCTION = re.compile(r"^[\da-f]+ <([^>]+)>:$")


def check_arm64_register(image, soname):
    # Context primitives intentionally save/restore x18. The rtld descriptor
    # resolver preserves it across its slow call, like its other GPRs.
    explicit_context = {
        "libc.so.6": {"getcontext", "setcontext", "swapcontext"},
        "ld-linux-aarch64.so.1": {"_dl_tlsdesc_dynamic"},
    }.get(soname, set())
    assembly = subprocess.check_output(
        ["aarch64-linux-gnu-objdump", "-d", image], text=True
    )
    function = ""
    for line in assembly.splitlines():
        if header := FUNCTION.match(line):
            function = header[1]
        if (
            (instruction := INSTRUCTION.match(line))
            and REGISTER_X18.search(instruction[1].split("//", 1)[0])
            and function not in explicit_context
        ):
            raise ValueError(f"Android x18 used by {image.name}:{function}")


def read_dependencies(image, machine, soname):
    with image.open("rb") as stream:
        header = stream.read(20)
    # ELF64, little endian, ET_DYN and the target e_machine.
    if (
        len(header) != 20
        or header[:6] != b"\x7fELF\x02\x01"
        or struct.unpack_from("<HH", header, 16) != (3, machine)
    ):
        raise ValueError(f"Wrong ELF type or architecture: {image}")

    dynamic = subprocess.check_output(
        ["readelf", "-Wd", image], env={**os.environ, "LC_ALL": "C"}, text=True
    )
    names = re.findall(r"\(SONAME\).*?\[([^\]]+)\]", dynamic)
    if names != [soname]:
        raise ValueError(f"Unexpected DT_SONAME in {image}: {names}")
    return set(re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dynamic))


def prepare_aliases(directory, aliases):
    directory.mkdir(exist_ok=True)
    if directory.is_symlink():
        raise ValueError(f"Expected a real alias directory: {directory}")

    links = {name: Path("..") / image for name, image in aliases.items()}
    removable = {STDCXX_SONAME: STDCXX_IMAGE, RETIRED_SONAME: RETIRED_IMAGE}
    stale = []
    for entry in directory.iterdir():
        if entry.is_symlink():
            target = entry.readlink()
            if target == links.get(entry.name):
                continue
            if (
                entry.name in removable
                and entry.name not in links
                and target == Path("..") / removable[entry.name]
            ):
                stale.append(entry)
                continue
        raise ValueError(f"Conflicting Guest library alias: {entry}")

    for name, target in links.items():
        link = directory / name
        if not link.is_symlink():
            link.symlink_to(target)

    for entry in stale:
        entry.unlink()


def publish_gconv(stage, output):
    previous = stage / "gconv.previous"
    destination = output / "gconv"
    if destination.is_symlink() or (
        destination.exists() and not destination.is_dir()
    ):
        raise ValueError(f"Expected a real gconv directory: {destination}")

    if destination.is_dir():
        destination.replace(previous)
    try:
        (stage / "gconv").replace(destination)
    except OSError:
        if previous.exists():
            previous.replace(destination)
        raise


def package(
    runtime, output, abi, loader, unwind, stdcxx, service, borrowed, dispatch
):
    base = json.loads((runtime / "manifest.json").read_text())
    if base.get("domain_abi") != 1 or base.get("abi") != abi:
        raise ValueError("Matching domain runtime manifest required")

    flags = output / "generated/abi-flags.txt"
    profiled = (
        flags.is_file()
        and "-DGW_RPC_PROFILE=1" in flags.read_text().splitlines()
    )
    if abi != "arm64-v8a":
        raise ValueError("Android requires arm64-v8a")
    machine = 183  # EM_AARCH64
    images = {
        "libguest_loader.so": (runtime / loader, loader),
        "libguest_libc.so": (runtime / "libc.so.6", "libc.so.6"),
        "libguest_pthread.so": (runtime / "libpthread.so.0", "libpthread.so.0"),
        "libguest_math.so": (runtime / "libm.so.6", "libm.so.6"),
        "libguest_dl.so": (runtime / "libdl.so.2", "libdl.so.2"),
        "libguest_rt.so": (runtime / "librt.so.1", "librt.so.1"),
        UNWIND_IMAGE: (unwind, "libgcc_s.so.1"),
    }
    if stdcxx:
        images[STDCXX_IMAGE] = (stdcxx, STDCXX_SONAME)

    if borrowed:
        if (
            "#define CARRIER_COMPAT 1"
            not in (borrowed / "probe-profile.h").read_text()
        ):
            raise ValueError("A carrier-compatible GNU provider is required")
        images["libguest_loader.so"] = (borrowed / "obj/elf/ld.so", loader)
        images["libguest_libc.so"] = (borrowed / "obj/libc.so", "libc.so.6")

    installed = base.get("libraries", {})
    installed.pop(RETIRED_SONAME, None)
    packaged = {soname for _, soname in images.values()}
    for soname, expected in installed.items():
        if not SONAME.fullmatch(soname):
            raise ValueError(f"Invalid installed glibc SONAME: {soname}")
        source = runtime / soname
        if hashlib.sha256(source.read_bytes()).hexdigest() != expected:
            raise ValueError(
                f"Installed glibc image does not match manifest: {source}"
            )
        if soname not in packaged:
            name = re.sub(r"[^a-z0-9]", "_", soname.lower())
            image = f"libguest_{name}.so"
            if image in images:
                raise ValueError(f"Guest package filename collision: {image}")
            images[image] = (source, soname)

    aliases = {}
    dependencies = {}
    for image, (source, soname) in images.items():
        dependencies[image] = read_dependencies(source, machine, soname)
        if borrowed and machine == 183:
            check_arm64_register(source, soname)
        if soname in aliases:
            raise ValueError(f"Conflicting Guest SONAME: {soname}")
        aliases[soname] = image

    for image, needed in dependencies.items():
        missing = needed - aliases.keys()
        if missing:
            raise ValueError(
                f"Missing Guest dependencies for {image}: {sorted(missing)}"
            )
    if dispatch:
        missing = (
            read_dependencies(dispatch, machine, "libguest_dispatch.so")
            - aliases.keys()
        )
        if missing:
            raise ValueError(
                f"Missing Guest dispatcher dependencies: {sorted(missing)}"
            )
        if machine == 183:
            check_arm64_register(dispatch, "libguest_dispatch.so")

    stale_images = [output / RETIRED_IMAGE]
    if not stdcxx:
        stale_images.append(output / STDCXX_IMAGE)
    for image in stale_images:
        if image.is_dir() and not image.is_symlink():
            raise ValueError(f"Conflicting Guest library image: {image}")

    # Prepare every image and hash before changing an existing package.
    with tempfile.TemporaryDirectory(
        prefix=".guest-stage-", dir=output
    ) as directory:
        stage = Path(directory)
        files = {image: source for image, (source, _) in images.items()}
        files["libguest_service.so"] = service
        if dispatch:
            files["libguest_dispatch.so"] = dispatch
        sha256 = {}
        for image, source in files.items():
            shutil.copy2(source, stage / image)
            sha256[image] = hashlib.sha256(
                (stage / image).read_bytes()
            ).hexdigest()

        gconv = runtime / "gconv"
        if installed:
            shutil.copytree(gconv, stage / "gconv")
            for path in sorted((stage / "gconv").rglob("*")):
                if path.is_file():
                    if borrowed and machine == 183 and path.suffix == ".so":
                        check_arm64_register(path, path.name)
                    sha256[str(path.relative_to(stage))] = hashlib.sha256(
                        path.read_bytes()
                    ).hexdigest()

        manifest = {
            "version": 1,
            "domain_abi": 1,
            "default_backend": "borrowed-carrier"
            if borrowed
            else "same-thread",
            "capabilities": {
                "native_unwind": os.environ.get("GW_NATIVE_UNWIND_INTEGRATION")
                == "1",
                "fixture_hooks": False,
                "rpc_profile": profiled,
            },
            "runtime": base,
            "sha256": sha256,
            "glibc_aliases": aliases,
        }
        (stage / "domain-runtime.json").write_text(
            json.dumps(manifest, indent=2) + "\n"
        )
        (stage / "glibc-libs.tsv").write_text(
            "".join(
                f"{name}\t{image}\t{sha256[image]}\n"
                for name, image in sorted(aliases.items())
            ),
            encoding="ascii",
        )

        prepare_aliases(output / "glibc-libs", aliases)
        for image in files:
            (stage / image).replace(output / image)
        for image in stale_images:
            image.unlink(missing_ok=True)
        if not dispatch:
            (output / "libguest_dispatch.so").unlink(missing_ok=True)
        if installed:
            publish_gconv(stage, output)

        for name in ("glibc-libs.tsv", "domain-runtime.json"):
            (stage / name).replace(output / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("abi", choices=("arm64-v8a",))
    parser.add_argument("loader")
    parser.add_argument("--unwind", type=Path)
    parser.add_argument("--libstdcxx", type=Path)
    parser.add_argument("--service", type=Path)
    parser.add_argument("--borrowed-provider", type=Path)
    parser.add_argument("--dispatch", type=Path)
    args = parser.parse_args()
    if bool(args.borrowed_provider) != bool(args.dispatch):
        parser.error("--borrowed-provider and --dispatch must be used together")
    try:
        package(
            args.runtime,
            args.output,
            args.abi,
            args.loader,
            args.unwind or args.output / UNWIND_IMAGE,
            args.libstdcxx,
            args.service or args.output / "libguest_service.so",
            args.borrowed_provider,
            args.dispatch,
        )
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(str(error)) from error


if __name__ == "__main__":
    main()
