"""Build a separate diagnostic zstd-jni ELF from the pinned upstream commit."""

import argparse
import hashlib
import json
import subprocess
import tempfile
from pathlib import Path

from instrument_zstd import HERE, REVISION, instrument


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source",
        type=Path,
        required=True,
        help="local zstd-jni Git checkout with the pinned commit",
    )
    parser.add_argument("--cc", default="aarch64-linux-gnu-gcc")
    parser.add_argument(
        "--guarded-copy",
        action="store_true",
        help="use guarded Guest buffers for critical array streaming",
    )
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="zstd-jni-audit-") as tmp:
        source = Path(tmp) / "source"
        subprocess.run(
            [
                "git",
                "clone",
                "--quiet",
                "--no-checkout",
                "--shared",
                str(args.source.resolve()),
                str(source),
            ],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(source), "checkout", "--quiet", REVISION],
            check=True,
        )
        instrument(source)
        native = source / "src/main/native"
        sources = sorted(native.glob("*.c"))
        for directory in (
            "legacy",
            "common",
            "compress",
            "decompress",
            "dictBuilder",
        ):
            sources.extend(sorted((native / directory).glob("*.c")))
        sources.extend(sorted((native / "decompress").glob("*.S")))
        flags = [
            "-std=c99",
            "-D_GNU_SOURCE",
            "-DDEBUG",
            "-DGW_ZSTD_JNI_AUDIT",
            f"-DGW_ZSTD_JNI_GUARDED_COPY={int(args.guarded_copy)}",
            "-DZSTD_LEGACY_SUPPORT=4",
            "-DZSTD_MULTITHREAD=1",
            "-fPIC",
            "-O2",
            "-g",
            "-fno-omit-frame-pointer",
            "-shared",
            "-pthread",
            "-Wl,--version-script=" + str(source / "libzstd-jni.so.map"),
            "-Wl,-Bsymbolic",
            "-Wl,-z,defs",
            "-I" + str(source / "jni"),
            "-I" + str(native),
            "-I" + str(native / "common"),
            "-I" + str(native / "legacy"),
        ]
        subprocess.run(
            [args.cc, *flags, "-o", str(args.out), *map(str, sources)],
            check=True,
        )
    info = {
        "upstream_commit": REVISION,
        "compiler": args.cc,
        "critical_mode": "copy" if args.guarded_copy else "raw",
        "flags": [flag.replace(str(source), "<source>") for flag in flags],
        "audit_header_sha256": hashlib.sha256(
            (HERE / "zstd_jni_audit.h").read_bytes()
        ).hexdigest(),
        "instrumenter_sha256": hashlib.sha256(
            (HERE / "instrument_zstd.py").read_bytes()
        ).hexdigest(),
        "elf_sha256": hashlib.sha256(args.out.read_bytes()).hexdigest(),
    }
    args.out.with_suffix(args.out.suffix + ".json").write_text(
        json.dumps(info, indent=2) + "\n"
    )
    print(json.dumps(info, indent=2))


if __name__ == "__main__":
    main()
