"""End-to-end CLI checks using actual packaged images and disposable mutations."""

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
JNI = "Java_net_jpountz_xxhash_XXHashJNI_XXH64BB"
SNAPPY = "__cxa_get_globals_fast"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument(
        "--expect-profile",
        help="require this measured profile on allowed entries",
    )
    parser.add_argument("--rocksdb", type=Path, required=True)
    parser.add_argument("--sqlite", type=Path, required=True)
    parser.add_argument(
        "--sdk-service",
        type=Path,
        default=ROOT / "android-jni/build/arm64-v8a/borrowed/libguest_service.so",
    )
    args = parser.parse_args()
    source = args.stage.resolve()
    lz4 = source / "libtrial_lz4.so"
    snappy = source / "libtrial_snappy.so"
    results = []

    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp)
        for lib in ["loader", "libc", "m"]:
            path = source / f"libtrial_{lib}.so"
            (stage / path.name).symlink_to(path)

        def check(case, image, entries, expected, code, candidate=False):
            command = [sys.executable, HERE / "route.py", "--stage", stage]
            if candidate:
                command.append("--probe-build")
            proc = subprocess.run(
                [*command, image, *entries],
                capture_output=True,
                check=False,
                text=True,
            )
            row = json.loads(proc.stdout)
            if row["decision"] != expected or proc.returncode != code:
                raise AssertionError(f"{case}: rc={proc.returncode} {row}")
            observation = {
                "name": case,
                "decision": row["decision"],
                "exit": code,
            }
            if expected == "allow_entry":
                if (
                    args.expect_profile
                    and row["profile"] != args.expect_profile
                ):
                    raise AssertionError(
                        f"{case}: matched {row['profile']}, expected {args.expect_profile}"
                    )
                observation["profile"] = row["profile"]
                observation["evidence_apk_sha256"] = row["evidence_apk_sha256"]
            results.append(observation)

        check(
            "hash and JNI direct buffer", lz4, ["XXH64", JNI], "allow_entry", 0
        )
        check("Snappy getter", snappy, [SNAPPY], "allow_entry", 0)
        check(
            "unreviewed Snappy symbol",
            snappy,
            ["__cxa_get_globals"],
            "existing_backend",
            10,
        )
        check(
            "one unreviewed entry in group",
            lz4,
            ["XXH64", "XXH64_update"],
            "existing_backend",
            10,
        )
        check("nonexistent export", lz4, ["no_such_entry"], "error", 30)
        check(
            "SDK service with fixed accesses",
            args.sdk_service,
            ["main"],
            "existing_backend",
            10,
        )
        check(
            "SQLite with no dynamic TLS relocs",
            args.sqlite,
            ["Java_org_sqlite_core_NativeDB_step"],
            "existing_backend",
            10,
        )
        check(
            "RocksDB with descriptors and signal diagnostics",
            args.rocksdb,
            ["rocksdb_open"],
            "existing_backend",
            10,
        )
        check(
            "explicit initial-exec fixture",
            source / "libtrial_ie.so",
            ["initial_exec_address"],
            "existing_backend",
            10,
        )

        adjacent = stage / "adjacent.so"
        adjacent.write_bytes(lz4.read_bytes() + b"\0")
        check(
            "different hash, identical entry bytes",
            adjacent,
            ["XXH64"],
            "unknown",
            20,
        )
        check(
            "probe mode cannot approve unknown module",
            adjacent,
            ["XXH64"],
            "unknown",
            20,
            True,
        )
        adjacent.write_bytes(lz4.read_bytes()[:-1])
        check("truncated section table", adjacent, ["XXH64"], "error", 30)
        adjacent.write_bytes(b"not an ELF")
        check("invalid ELF", adjacent, ["XXH64"], "error", 30)
        fifo = stage / "not-a-file"
        os.mkfifo(fifo)
        check("non-regular input", fifo, ["XXH64"], "error", 30)

        loader = stage / "libtrial_loader.so"
        loader.unlink()
        check("missing transitive loader", snappy, [SNAPPY], "error", 30)
        loader.symlink_to(source / "libtrial_m.so")
        check("wrong provider SONAME", snappy, [SNAPPY], "error", 30)
        loader.unlink()
        loader.write_bytes((source / loader.name).read_bytes() + b"\0")
        check("adjacent dependency hash", snappy, [SNAPPY], "unknown", 20)
        check(
            "measurement-only build of a new loader",
            snappy,
            [SNAPPY],
            "unknown",
            0,
            True,
        )
        loader.write_bytes(b"bad")
        check(
            "malformed provider even in probe mode",
            snappy,
            [SNAPPY],
            "error",
            30,
            True,
        )
    print(
        json.dumps(
            {"schema": 1, "passed": len(results), "cases": results}, indent=2
        )
    )


if __name__ == "__main__":
    main()
