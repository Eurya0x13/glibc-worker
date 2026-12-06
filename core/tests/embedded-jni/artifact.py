"""Fetch pinned codec JARs and run the Snappy HotSpot desktop controls."""

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import zipfile
from http.client import HTTPException
from pathlib import Path
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
CONFIG = HERE.parents[2] / "jvm-jni/tests/config"
JAR_SHA = "1c03ce77b3f2e926c25a952612e372404d80bc88c6c8052bede964804fabd732"
MAVEN_CENTRAL = "https://repo.maven.apache.org/maven2/"
MAVEN_MIRROR = "https://maven-central.storage-download.googleapis.com/maven2/"
ZSTD_JAR_PATH = "com/github/luben/zstd-jni/1.5.7-6/zstd-jni-1.5.7-6.jar"
ZSTD_JAR_SHA = (
    "8d6feb1da335f3ab13c584c613e23c7b3c61b392e37956872057baf8f0ca1d6f"
)
ZSTD_1_5_7_4_SHA = (
    "e7f064bf1eab83fa785cf587f657f09649e3b0af6f27caa5382416953b5a35f8"
)
NATIVES = {
    "aarch64": (
        183,
        "d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54",
    ),
    "x86_64": (
        62,
        "1b6b9db29b2603be5bb69bf76af473731499a92db3defab605ef98d4656583e4",
    ),
}
CLASS = "probe.snappy.Payload"
RESULT = (
    "decoded=7 exception=java.io.IOException error=FAILED_TO_UNCOMPRESS(5) "
    "callback=SnappyNative.throw_error retry=7"
)


def fetch_jar(name, url, sha, out):
    path = out / f"{name}.jar"
    if path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == sha:
        print(f"{path.name}: cached SHA-256 verified", flush=True)
        return

    urls = [url]
    if url.startswith(MAVEN_CENTRAL):
        urls.append(MAVEN_MIRROR + url.removeprefix(MAVEN_CENTRAL))

    for source in urls:
        try:
            with urlopen(source, timeout=20) as response:
                data = response.read()
        except (OSError, HTTPException) as error:
            print(f"{source}: {error}", flush=True)
            continue
        if hashlib.sha256(data).hexdigest() != sha:
            print(f"{source}: unexpected SHA-256 for {path.name}", flush=True)
            continue

        path.write_bytes(data)
        print(f"{source}: {path.name} SHA-256 verified", flush=True)
        return

    raise SystemExit(f"Unable to fetch a verified {path.name}")


def fetch_release_jars(out):
    out.mkdir(exist_ok=True, parents=True)
    catalog = json.loads((CONFIG / "native-jars.json").read_text())
    pins = {row["id"]: row for row in catalog}
    fetch_jar("snappy", pins["snappy"]["url"], JAR_SHA, out)
    fetch_jar("lz4", pins["lz4"]["url"], pins["lz4"]["jar_sha256"], out)
    fetch_jar("zstd", MAVEN_CENTRAL + ZSTD_JAR_PATH, ZSTD_JAR_SHA, out)


def stage_codecs(lz4, zstd, abi, lib):
    catalog = json.loads((CONFIG / "native-jars.json").read_text())
    lz4_release = next(row for row in catalog if row["id"] == "lz4")
    zstd_release = json.loads((CONFIG / "targets.json").read_text())[abi]
    zstd_sha = ZSTD_JAR_SHA
    if (
        zstd
        and hashlib.sha256(zstd.read_bytes()).hexdigest() == ZSTD_1_5_7_4_SHA
    ):
        # Distant Horizons 2.3.6-b bundles this unchanged Zstd JNI release.
        zstd_sha = ZSTD_1_5_7_4_SHA
        arch, digest = {
            "arm64-v8a": (
                "aarch64",
                "845f211af0b13de2ce48693bd79a64d53d1fb0ec8424575f5083e04473ea96c0",
            ),
            "x86_64": (
                "amd64",
                "e7034df6d025cb028a33cd6b804fe913c3c63b9c606739639e150e4eb319cc7e",
            ),
        }[abi]
        zstd_release = {
            "zstd_resource": f"linux/{arch}/libzstd-jni-1.5.7-4.so",
            "zstd_sha256": digest,
        }
    pins = {
        "lz4": (lz4, lz4_release["jar_sha256"], lz4_release["targets"][abi]),
        "zstd": (
            zstd,
            zstd_sha,
            {
                "resource": zstd_release["zstd_resource"],
                "sha256": zstd_release["zstd_sha256"],
            },
        ),
    }
    machine = 183 if abi == "arm64-v8a" else 62
    for name, (jar, sha, target) in pins.items():
        if jar is None:
            continue
        if hashlib.sha256(jar.read_bytes()).hexdigest() != sha:
            raise ValueError(f"Unexpected release JAR: {jar}")
        with zipfile.ZipFile(jar) as archive:
            elf = archive.read(target["resource"])
        if (
            elf[:7] != b"\x7fELF\x02\x01\x01"
            or struct.unpack_from("<HH", elf, 16) != (3, machine)
            or hashlib.sha256(elf).hexdigest() != target["sha256"]
        ):
            raise ValueError(
                f"Unexpected {abi} release image: {target['resource']}"
            )
        (lib / f"libtrial_{name}.so").write_bytes(elf)


def prepare(jar, out, jdk, *, rt_jar=None):
    if hashlib.sha256(jar.read_bytes()).hexdigest() != JAR_SHA:
        raise ValueError("Expected the unmodified snappy-java 1.1.10.12 JAR")
    with zipfile.ZipFile(jar) as archive:
        for arch, (machine, digest) in NATIVES.items():
            lib = f"org/xerial/snappy/native/Linux/{arch}/libsnappyjava.so"
            elf = archive.read(lib)
            if (
                elf[:7] != b"\x7fELF\x02\x01\x01"
                or struct.unpack_from("<HH", elf, 16) != (3, machine)
                or hashlib.sha256(elf).hexdigest() != digest
            ):
                raise ValueError("Unexpected native artifact: " + lib)
            path = out / arch / "libsnappyjava.so"
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(elf)

    target = (
        ["-source", "8", "-target", "8", "-bootclasspath", rt_jar]
        if rt_jar
        else ["--release", "11"]
    )
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        subprocess.run(
            [
                jdk / "bin/javac",
                *target,
                "-cp",
                jar,
                "-d",
                tmp,
                HERE / "Payload.java",
                HERE / "Overloads.java",
                HERE / "ReleaseCodecs.java",
                HERE / "signals" / "SignalWindow.java",
                HERE / "signals" / "PrivateWait.java",
                HERE / "recovery" / "RecoveryWindow.java",
                HERE.parent
                / "arm64-carrier/embedded-hotspot/MappedFileFault.java",
            ],
            check=True,
        )
        payload = out / "payload.jar"
        subprocess.run(
            [jdk / "bin/jar", "cf", payload, "-C", tmp, "."], check=True
        )
    return payload


def native_trace_matches(trace, dso, bundled=False):
    log = trace.read_text()
    loaded = re.findall(
        r"Loaded library " + re.escape(str(dso)) + r", handle (0x[0-9a-f]+)$",
        log,
        re.MULTILINE,
    )
    if len(loaded) != 1:
        return False
    handle = loaded[0]
    suffixes = [
        "isValidCompressedBuffer__JJJ",
        "uncompressedLength__JJ",
        "rawUncompress__JJJ",
    ]
    if bundled:
        for kind in ["Ljava_lang_Object_2", "Ljava_nio_ByteBuffer_2"]:
            for method in ["rawCompress", "rawUncompress"]:
                suffixes.append(f"{method}__{kind}II{kind}I")
            for method in ["uncompressedLength", "isValidCompressedBuffer"]:
                suffixes.append(f"{method}__{kind}II")
        suffixes.append("maxCompressedLength")
    return (
        all(
            f"Found Java_org_xerial_snappy_SnappyNative_{s} in library with handle {handle}\n"
            in log
            for s in suffixes
        )
        and "unloading class org.xerial.snappy.SnappyNative " in log
        and "Unloaded library with handle " + handle + "\n" in log
    )


def desktop(jar, out, jdk, payload):
    dso = out / "x86_64/libsnappyjava.so"
    controls = out / "controls"
    controls.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=controls) as tmp:
        empty = Path(tmp)
        invalid = controls / dso.name
        invalid.write_bytes(b"Invalid Snappy control image")
        # Absolute loading must work with an empty lookup directory. Each negative
        # control leaves the alternative route available to expose accidental fallback.
        cases = [
            ("absolute", dso, empty, True),
            ("logical", dso, dso.parent, True),
            ("absolute", invalid, dso.parent, False),
            ("logical", dso, empty, False),
        ]
        for mode, path, lookup, success in cases:
            label = mode + ("-pass" if success else "-reject")
            trace = out / (label + ".hotspot.log")
            command = [
                jdk / "bin/java",
                "-Xcheck:jni",
                "-Xlog:library=debug,class+unload=info:file=" + str(trace),
                "-Djava.library.path=" + str(lookup),
                "-cp",
                payload,
                CLASS,
                mode,
                path,
                jar,
            ]
            proc = subprocess.run(
                command, text=True, capture_output=True, check=False, timeout=30
            )
            output = proc.stdout + proc.stderr
            (out / (label + ".log")).write_text(output)
            if success:
                expected = f"mode={mode} {RESULT} loader_collected=true"
                if not (
                    proc.returncode == 0
                    and expected in proc.stdout.splitlines()
                    and native_trace_matches(trace, dso)
                ):
                    raise ValueError(
                        f"{label}: missing native load, workload result or unload; see {trace}"
                    )
            else:
                method = "load" if mode == "absolute" else "loadLibrary"
                if not (
                    proc.returncode
                    and "java.lang.UnsatisfiedLinkError" in output
                    and "org.xerial.snappy.SnappyLoader.loadNativeLibrary("
                    in output
                    and f"java.lang.System.{method}(" in output
                ):
                    raise ValueError(
                        f"{label}: original loader did not reject through {method}: {output}"
                    )
            print(label, "PASS", flush=True)

        bundled_controls(jar, out, jdk, payload, empty)


def bundled_controls(jar, out, jdk, payload, empty):
    """Run the original resource path and distinguish extraction failures from successful fallback."""
    library_dir = out / "x86_64"
    external = library_dir / "libsnappyjava.so"
    blocked = empty / "not-a-directory"
    blocked.write_text("Cannot create a native module under a regular file.\n")
    extraction = empty / "extracted"
    extraction.mkdir()
    marker = "org.xerial.snappy.SnappyLoader.extractLibraryFile("
    suffix = (
        " resource=Linux/x86_64 extracted_sha256="
        + NATIVES["x86_64"][1]
        + " heap=7/7 direct=7/7 overload_exceptions=2 roundtrips=257/1048576 loader_collected=true"
    )
    for label, temporary, search in [
        ("bundled-pass", extraction, empty),
        ("bundled-reject", blocked, empty),
        ("bundled-fallback-reject", blocked, library_dir),
    ]:
        trace = out / (label + ".hotspot.log")
        command = [
            jdk / "bin/java",
            "-Xcheck:jni",
            "-Xlog:library=debug,class+unload=info:file=" + str(trace),
            "-Djava.library.path=" + str(search),
            "-Djava.io.tmpdir=" + str(temporary),
            "-cp",
            payload,
            CLASS,
            "bundled",
            empty / "unused.so",
            jar,
        ]
        proc = subprocess.run(
            command, text=True, capture_output=True, check=False, timeout=30
        )
        output = proc.stdout + proc.stderr
        (out / (label + ".log")).write_text(output)
        library_log = trace.read_text()
        if label == "bundled-pass":
            loaded = re.findall(
                r"Loaded library ("
                + re.escape(str(extraction))
                + r"/snappy-[^/,]+-libsnappyjava\.so), handle 0x[0-9a-f]+$",
                library_log,
                re.MULTILINE,
            )
            ok = (
                not proc.returncode
                and f"mode=bundled {RESULT}{suffix}" in proc.stdout.splitlines()
                and len(loaded) == 1
                and native_trace_matches(trace, Path(loaded[0]), bundled=True)
            )
        elif label == "bundled-reject":
            ok = (
                proc.returncode
                and marker in output
                and "java.lang.UnsatisfiedLinkError" in output
                and "java.lang.System.loadLibrary(" in output
            )
        else:
            ok = (
                proc.returncode
                and marker in output
                and "Snappy used the system-library fallback" in output
                and f"Loaded library {external}, handle " in library_log
            )
        if not ok:
            raise ValueError(
                f"{label}: unexpected result; see {out / (label + '.log')} and {trace}"
            )
        print(label, "PASS", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["fetch", "prepare", "desktop"])
    parser.add_argument("--jar", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--java-home", type=Path, default=os.environ.get("JAVA_HOME")
    )
    args = parser.parse_args()
    if args.command == "fetch":
        fetch_release_jars(args.out)
        return
    if args.jar is None:
        parser.error("--jar is required for prepare and desktop")

    jdk = args.java_home or Path(shutil.which("javac")).resolve().parents[1]
    jar, out = args.jar.resolve(), args.out.resolve()
    payload = prepare(jar, out, jdk)
    if args.command == "desktop":
        desktop(jar, out, jdk, payload)


if __name__ == "__main__":
    main()
