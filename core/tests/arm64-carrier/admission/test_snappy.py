"""Check entry-level admission against the four measured APKs."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PREFIX = "Java_org_xerial_snappy_SnappyNative_"
ENTRIES = [
    PREFIX + "isValidCompressedBuffer__JJJ",
    PREFIX + "uncompressedLength__JJ",
    PREFIX + "rawUncompress__JJJ",
]
GETTER = "__cxa_get_globals_fast"
OBJECT = PREFIX + "rawUncompress__Ljava_lang_Object_2IILjava_lang_Object_2I"
BUFFER = PREFIX + "uncompressedLength__Ljava_nio_ByteBuffer_2II"


def extract(apk, stage, expected):
    if hashlib.sha256(apk.read_bytes()).hexdigest() != expected:
        raise ValueError(f"Unexpected APK bytes: {apk}")

    stage.mkdir()
    with zipfile.ZipFile(apk) as archive:
        for name in ("loader", "libc", "m", "snappy"):
            elf = f"libtrial_{name}.so"
            (stage / elf).write_bytes(archive.read("lib/arm64-v8a/" + elf))


def check(case, stage, entries, decision, code, *, profile=None, probe=False):
    command = [sys.executable, HERE / "route.py", "--stage", stage]
    if probe:
        command.append("--probe-build")
    proc = subprocess.run(
        [*command, stage / "libtrial_snappy.so", *entries],
        capture_output=True,
        text=True,
        check=False,
    )
    row = json.loads(proc.stdout)
    if (row["decision"], proc.returncode, row.get("profile")) != (
        decision,
        code,
        profile,
    ):
        raise AssertionError(f"{case}: rc={proc.returncode} {row}")
    print(f"{case}: {row['decision']} (exit {proc.returncode})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in (
        "snappy-java-art",
        "art-jni-baseline",
        "art-jni-guarded",
        "advanced-art",
    ):
        parser.add_argument("--" + flag, dest=flag, type=Path, required=True)
    args = parser.parse_args()
    policy = json.loads((HERE / "policy.json").read_text())
    current = "snappy-java-art"

    with tempfile.TemporaryDirectory() as tmp:
        for name, apk in vars(args).items():
            stage = Path(tmp, name)
            extract(apk, stage, policy["profiles"][name]["apk_sha256"])
            if name == current:
                for symbol in ENTRIES:
                    check(
                        symbol,
                        stage,
                        [symbol],
                        "allow_entry",
                        0,
                        profile=current,
                    )
                check(
                    "all three",
                    stage,
                    ENTRIES,
                    "allow_entry",
                    0,
                    profile=current,
                )
                for overload in [OBJECT, BUFFER]:
                    check(
                        overload,
                        stage,
                        [overload],
                        "existing_backend",
                        10,
                        probe=True,
                    )
                check(
                    "mixed overloads",
                    stage,
                    [*ENTRIES, OBJECT],
                    "existing_backend",
                    10,
                )
                check(
                    "mixed evidence",
                    stage,
                    [*ENTRIES, GETTER],
                    "existing_backend",
                    10,
                    probe=True,
                )
                # Keep the independent prototype build's original getter probe working.
                check("getter strict", stage, [GETTER], "unknown", 20)
                check(
                    "getter probe only",
                    stage,
                    [GETTER],
                    "unknown",
                    0,
                    probe=True,
                )
            else:
                check(
                    name + " getter",
                    stage,
                    [GETTER],
                    "allow_entry",
                    0,
                    profile=name,
                )
                for symbol in ENTRIES:
                    check(
                        name + " " + symbol,
                        stage,
                        [symbol],
                        "existing_backend",
                        10,
                        probe=True,
                    )

        stage = Path(tmp, current)
        dep = stage / "libtrial_libc.so"
        with dep.open("ab") as target:
            target.write(b"\0")
        check("adjacent libc", stage, ENTRIES, "unknown", 20, probe=True)
        dep.write_bytes((Path(tmp, "advanced-art") / dep.name).read_bytes())
        check("mixed providers", stage, ENTRIES, "unknown", 20, probe=True)


if __name__ == "__main__":
    main()
