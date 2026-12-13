"""Inspect exact GNU AArch64 images, without executing or rewriting them."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import zipfile
from collections import Counter
from pathlib import Path

ARCH = "aarch64-linux-gnu-"
SIGNAL = re.compile(
    r"(?:__)?(?:sig(?:action(?:64)?|altstack|nal|procmask|pending|suspend|wait(?:info)?|timedwait|queue)|"
    r"signalfd(?:4)?|rt_(?:sig\w+|tgsigqueueinfo)|(?:p|t|tg)?kill|killpg|raise|abort|"
    r"pthread_(?:sig(?:mask|queue)|kill|cancel|create|key_create|setspecific)|syscall)"
)
BRANCH = re.compile(r"\b(?:b|bl)\s+[\da-f]+ <([^>]+)>\s*$")
CS = "_ZN7rocksdb4port24InstallStackTraceHandlerEv"


def invoke(*args):
    return subprocess.check_output(
        args, text=True, env={**os.environ, "LC_ALL": "C"}
    )


def instructions(path):
    counts = Counter()
    registration = []
    owner = ""
    with subprocess.Popen(
        [ARCH + "objdump", "-dr", path],
        stdout=subprocess.PIPE,
        text=True,
        env={**os.environ, "LC_ALL": "C"},
    ) as proc:
        for line in proc.stdout:
            if line.endswith(">:\n"):
                owner = line.partition("<")[2][:-3]
            if "tpidr_el0" in line:
                if "\tmrs\t" in line:
                    counts["tp_reads"] += 1
                if "\tmsr\t" in line:
                    counts["tp_writes"] += 1
            if "\tsvc\t" in line:
                counts["svc_sites"] += 1
            if "@plt>" not in line and CS not in line:
                continue
            m = BRANCH.search(line)
            if m:
                callee = m[1].removesuffix("@plt")
                if callee in {"signal", "sigaction", "kill", "raise", CS}:
                    registration.append(
                        [owner, line.split(":")[0].strip(), callee]
                    )
        if proc.wait():
            raise SystemExit(f"disassembly failed for {path}")
    return dict(counts), registration


def inspect(path, label, sha=None, **identity):
    header = invoke("readelf", "-hW", path)
    if not re.search(r"Machine:\s*AArch64\b", header):
        raise SystemExit(f"unexpected machine for {label}")
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if sha and sha != digest:
        raise SystemExit(f"unexpected GNU ELF checksum for {label}")

    dyn = invoke("readelf", "-dW", path)
    reloc = invoke("readelf", "-rW", path)
    sym = invoke("readelf", "--dyn-syms", "-W", path)
    ph = invoke("readelf", "-lW", path)
    imports = set(re.findall(r"\bUND\s+([a-zA-Z_][a-zA-Z_0-9]*)", sym))
    counts, calls = instructions(path)
    return {
        "name": label,
        **identity,
        "sha256": digest,
        "needed": re.findall(r"\(NEEDED\)[^\n]*\[([^\]]+)\]", dyn),
        "pt_tls": bool(re.search(r"^\s*TLS\s", ph, re.MULTILINE)),
        "tls_relocs": dict(
            Counter(re.findall(r"\bR_AARCH64_(?:AUTH_)?TLS\w+", reloc))
        ),
        "imports_selected": sorted(n for n in imports if SIGNAL.fullmatch(n)),
        "disassembly": counts,
        "direct_signal_calls": calls,
    }


def jar_elf(work, jar, resource, **identity):
    with zipfile.ZipFile(jar) as z:
        image = work / (jar.stem + "--" + Path(resource).name)
        image.write_bytes(z.read(resource))
    return inspect(
        image,
        jar.name + "/" + resource,
        jar_sha256=hashlib.sha256(jar.read_bytes()).hexdigest(),
        **identity,
    )


def main():
    root = Path(__file__).resolve().parents[4]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--runtime", required=True, type=Path, help="domain-runtime directory"
    )
    parser.add_argument(
        "--compat",
        required=True,
        type=Path,
        help="SDK compat directory with C++ runtime",
    )
    parser.add_argument(
        "--service",
        type=Path,
        default=root / "android-jni/build/arm64-v8a/borrowed/libguest_service.so",
    )
    parser.add_argument("--jars", default=root / "jvm-jni/vendor", type=Path)
    parser.add_argument("--mod", type=Path, action="append", default=[])
    parser.add_argument("--work", required=True, type=Path)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(exist_ok=True, parents=True)
    rows = [
        inspect(args.runtime / name, name)
        for name in ("libc.so.6", "ld-linux-aarch64.so.1")
    ]
    for name, artifact in (
        ("libstdc++.so.6", "libguest_stdcpp.so"),
        ("libgcc_s.so.1", "libguest_unwind.so"),
        ("C++ compatibility test Guest service", "libguest_service.so"),
    ):
        rows.append(inspect(args.compat / artifact, name))
    rows.append(inspect(args.service, "SDK Guest service"))
    config = root / "jvm-jni/tests/config"
    for record in json.loads((config / "native-jars.json").read_text()):
        jar = args.jars / (record["name"] + "-" + record["version"] + ".jar")
        target = record["targets"]["arm64-v8a"]
        rows.append(
            jar_elf(work, jar, target["resource"], sha=target["sha256"])
        )
    zstd = json.loads((config / "targets.json").read_text())["arm64-v8a"]
    rows.append(
        jar_elf(
            work,
            args.jars / "zstd-jni-1.5.7-6.jar",
            zstd["zstd_resource"],
            sha=zstd["zstd_sha256"],
        )
    )
    for mod in args.mod:
        with zipfile.ZipFile(mod) as z:
            resources = sorted(
                n
                for n in z.namelist()
                if n.endswith(".so")
                and "aarch64" in n.lower()
                and "linux" in n.lower()
                and "android" not in n.lower()
                and "musl" not in n.lower()
            )
        for name in resources:
            rows.append(jar_elf(work, mod, name))
    print(
        json.dumps(
            {
                "objdump": invoke(ARCH + "objdump", "--version").splitlines()[
                    0
                ],
                "images": rows,
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
