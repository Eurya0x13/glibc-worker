"""Package the pinned Android JRE for embedded HotSpot instrumentation."""

import json
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORE = HERE.parents[2]
ROOT = CORE.parent
HOT = ROOT / "jvm-jni/tests/same-thread"
ARTIFACT = "pojav-17-ec28559-arm64-v8a"
sys.path.insert(0, str(ROOT / "jvm-jni/tests/scripts"))
from jre_artifacts import select, verify_home


def run(*args):
    subprocess.run([str(arg) for arg in args], check=True)


def create_header(jre, profile, output):
    verify_home(jre, profile)
    fields = {
        "JRE_PATH_CACHE_SIZE": "0",
        "JRE_PATH_CACHE_OFFSET": "0UL",
        "JRE_LIBJVM_SHA256": json.dumps(profile["libjvm"]["sha256"]),
        "JRE_LIBJVM_PATH": json.dumps(profile["libjvm"]["path"]),
        "JRE_ARTIFACT_ID": json.dumps(profile["id"]),
        "JRE_EXPECTED_MAJOR": str(profile["major"]),
    }
    if profile["startup"] == "saved-jvm-path":
        fields.update(private_path_cache(jre / profile["libjvm"]["path"]))
    elif profile["startup"] == "public-layout":
        fields["JRE_PUBLIC_STARTUP"] = "1"
    else:
        raise ValueError("Unreviewed embedded JRE startup layout")
    output.write_text("".join(f"#define {k} {v}\n" for k, v in fields.items()))


def private_path_cache(libjvm):
    symbols = subprocess.check_output(["readelf", "-Ws", libjvm], text=True)
    matches = re.findall(
        r"^\s*\d+:\s+([a-f0-9]+)\s+4096\s+OBJECT\s+LOCAL\s+DEFAULT\s+\d+\s+_ZL14saved_jvm_path$",
        symbols,
        re.MULTILINE,
    )
    if len(matches) != 1:
        raise ValueError("Pinned Pojav JVM path layout changed")
    return {
        "JRE_PATH_CACHE_SIZE": "4096",
        "JRE_PATH_CACHE_OFFSET": f"0x{matches[0]}UL",
    }


def stage_jre(jre, lib, *, private_vm=False, boot_dir=Path("lib")):
    names = ("jvm", "java", "verify", "zip", "nio", "net")
    if boot_dir == Path("lib"):
        names += ("extnet", "jimage")

    for name in names:
        if name == "jvm" and private_vm:
            continue
        filename = f"lib{name}.so"
        source = jre / boot_dir / ("server" if name == "jvm" else "")
        shutil.copyfile(source / filename, lib / filename)


def package(
    out,
    manifest,
    apk,
    jre,
    lib,
    android_jar,
    tools,
    java,
    assets,
    *,
    abi="arm64-v8a",
):
    base = out / "base.apk"
    run(
        tools / "aapt2",
        "link",
        "-I",
        android_jar,
        "--manifest",
        manifest,
        "-o",
        base,
    )
    with zipfile.ZipFile(base, "a", zipfile.ZIP_DEFLATED, compresslevel=1) as z:
        z.write(out / "dex/classes.dex", "classes.dex")
        for name, path in assets.items():
            z.write(path, "assets/" + name)
        for p in sorted(lib.glob("*.so")):
            z.write(p, f"lib/{abi}/" + p.name)

        java_lib = jre / "lib"
        classes = [java_lib / "modules"]
        if (java_lib / "rt.jar").is_file():
            classes = [
                *sorted(java_lib.glob("*.jar")),
                *sorted((java_lib / "ext").glob("*.jar")),
                *sorted(java_lib.glob("*.properties")),
                java_lib / "currency.data",
                java_lib / "meta-index",
            ]
        for p in [
            jre / "release",
            *classes,
            java_lib / "tzdb.dat",
            *sorted((jre / "conf").rglob("*")),
            *sorted((java_lib / "security").rglob("*")),
        ]:
            if p.is_file():
                z.write(p, "assets/jre/" + str(p.relative_to(jre)))

    run(tools / "zipalign", "-f", "-p", "4", base, out / "aligned.apk")
    key = out / "local.jks"
    if not key.exists():
        run(
            java / "keytool",
            "-genkeypair",
            "-alias",
            "test",
            "-keystore",
            key,
            "-storepass",
            "android",
            "-keypass",
            "android",
            "-keyalg",
            "RSA",
            "-validity",
            "365",
            "-dname",
            "CN=Local Dual VM Test",
        )
    run(
        tools / "apksigner",
        "sign",
        "--ks",
        key,
        "--ks-pass",
        "pass:android",
        "--out",
        apk,
        out / "aligned.apk",
    )
    run(tools / "apksigner", "verify", apk)
