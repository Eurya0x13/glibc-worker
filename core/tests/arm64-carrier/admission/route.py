"""Route specific GNU entry points against the isolated ARM64 test fixture."""

import argparse
import hashlib
import json
import os
import re
import stat
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROVIDERS = {
    "ld-linux-aarch64.so.1": ("libtrial_loader.so", []),
    "libc.so.6": ("libtrial_libc.so", ["ld-linux-aarch64.so.1"]),
    "libm.so.6": ("libtrial_m.so", ["libc.so.6", "ld-linux-aarch64.so.1"]),
}
RC = {"allow_entry": 0, "existing_backend": 10, "unknown": 20, "error": 30}
EHDR = struct.Struct("<16sHHIQQQIHHHHHH")
PHDR = struct.Struct("<IIQQQQQQ")
SHDR = struct.Struct("<IIQQQQIIQQ")


class UnknownImage(ValueError):
    """A well-formed feature outside this fixture's inspection contract."""


def check_headers(data):
    if len(data) < 16 or data[:4] != b"\x7fELF" or data[6] != 1:
        raise ValueError("bad ELF identification")
    if data[4] not in (1, 2) or data[5] not in (1, 2):
        raise ValueError("invalid ELF class or byte order")
    if len(data) < (52 if data[4] == 1 else 64):
        raise ValueError("truncated ELF header")
    if data[4:6] != bytes((2, 1)):
        raise UnknownImage("only little-endian ELF64 is supported")
    (
        _,
        kind,
        machine,
        version,
        _,
        phoff,
        shoff,
        _,
        ehsize,
        phsize,
        phnum,
        shsize,
        shnum,
        shstr,
    ) = EHDR.unpack_from(data)
    if ehsize != EHDR.size or version != 1:
        raise ValueError("invalid ELF64 header")
    if machine != 183 or kind not in {2, 3}:
        raise UnknownImage("expected an AArch64 executable or shared object")
    if phnum == 0xFFFF or shstr == 0xFFFF or (shoff and not shnum):
        raise UnknownImage("extended ELF numbering is outside this probe")
    if (
        not phnum
        or phsize != PHDR.size
        or phoff < ehsize
        or phoff + phnum * phsize > len(data)
    ):
        raise ValueError("invalid program-header bounds")
    if shnum and (
        shsize != SHDR.size
        or shoff < ehsize
        or shoff + shnum * shsize > len(data)
        or shstr >= shnum
    ):
        raise ValueError("invalid section-header bounds")
    if not shnum and shstr:
        raise ValueError("invalid section-name table index")

    load = dynamic = False
    for i in range(phnum):
        typ, _, off, _, _, size, mem, _ = PHDR.unpack_from(
            data, phoff + i * phsize
        )
        if size and off + size > len(data):
            raise ValueError("truncated ELF segment")
        if typ == 1 and size > mem:
            raise ValueError("invalid PT_LOAD sizes")
        load |= typ == 1
        dynamic |= typ == 2
    if not load:
        raise ValueError("no PT_LOAD")
    for i in range(shnum):
        _, typ, _, _, off, size, *_ = SHDR.unpack_from(data, shoff + i * shsize)
        if typ != 8 and size and off + size > len(data):
            raise ValueError("truncated ELF section")
    if not dynamic or not shnum:
        raise UnknownImage(
            "a dynamic ELF with inspectable sections is required"
        )


def inspect(path):
    # Hash and inspect the same immutable snapshot. The result only describes
    # the bytes inspected here; it does not authorize a subsequent path lookup.
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
    with os.fdopen(fd, "rb") as source:
        if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
            raise ValueError("expected a regular ELF file")
        data = source.read()
    check_headers(data)
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / "image"
        image.write_bytes(data)
        proc = subprocess.run(
            ["readelf", "-W", "-d", "--dyn-syms", "-r", image],
            text=True,
            check=False,
            capture_output=True,
            env={**os.environ, "LC_ALL": "C"},
        )
    if proc.returncode or proc.stderr:
        raise ValueError(
            "readelf could not inspect cleanly: " + proc.stderr.strip()
        )
    soname = re.findall(r"\(SONAME\).*?\[([^\]]+)\]", proc.stdout)
    if len(soname) > 1:
        raise ValueError("multiple DT_SONAME entries")
    symbols = set()
    for line in proc.stdout.splitlines():
        fields = line.split()
        if (
            len(fields) >= 8
            and fields[0][:-1].isdigit()
            and fields[3] == "FUNC"
            and fields[4] in {"GLOBAL", "WEAK"}
            and fields[5] in {"DEFAULT", "PROTECTED"}
            and fields[6].isdigit()
        ):
            symbols.add(fields[7].split("@", 1)[0])
    return {
        "sha256": hashlib.sha256(data).hexdigest(),
        "symbols": symbols,
        "soname": soname[0] if soname else None,
        "needed": re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", proc.stdout),
        "tls": sorted(
            set(re.findall(r"\bR_AARCH64_(?:AUTH_)?TLS\w+", proc.stdout))
        ),
    }


def outcome(decision, reason, **details):
    return {"decision": decision, "reason": reason, **details}


def closure(stage, needed):
    pending = list(needed)
    providers = {}
    while pending:
        name = pending.pop()
        if name in providers:
            continue
        if name not in PROVIDERS:
            raise UnknownImage("unreviewed dependency: " + name)
        package_file, expected = PROVIDERS[name]
        image = inspect(stage / package_file)
        if image["soname"] != name or image["needed"] != expected:
            raise ValueError(
                "unexpected SONAME or dependency graph: " + package_file
            )
        providers[name] = image["sha256"]
        pending.extend(image["needed"])
    return providers


def decide(module, entries, stage, policy):
    image = inspect(module)
    digest = image["sha256"]
    context = {
        "sha256": digest,
        "entries": entries,
        "tls_relocations": image["tls"],
    }
    legacy = policy["legacy"].get(digest)
    if legacy:
        return outcome("existing_backend", legacy["reason"], **context)
    if {"R_AARCH64_TLS_TPREL64", "R_AARCH64_TLS_TPREL"} & set(image["tls"]):
        return outcome(
            "existing_backend", "fixed-offset IE relocation", **context
        )
    module_rule = policy["entries"].get(digest)
    if not module_rule:
        return outcome("unknown", "unreviewed module bytes", **context)
    if image["needed"] != module_rule["needed"]:
        raise ValueError("inconsistent dependency evidence for pinned image")
    missing = sorted(set(entries) - image["symbols"])
    if missing:
        return outcome(
            "error", "missing exported function", missing=missing, **context
        )
    rules = {
        symbol: group
        for group in module_rule["groups"]
        for symbol in group["symbols"]
    }
    unvalidated = sorted(set(entries) - rules.keys())
    if unvalidated:
        return outcome(
            "existing_backend",
            "unreviewed entry",
            unreviewed=unvalidated,
            **context,
        )

    providers = closure(stage, image["needed"])
    matched = []
    for name, tested in policy["profiles"].items():
        if all(tested["providers"].get(k) == v for k, v in providers.items()):
            if all(name in rules[entry]["profiles"] for entry in entries):
                return outcome(
                    "allow_entry",
                    "matched tested entry and dependency closure",
                    profile=name,
                    evidence_apk_sha256=tested["apk_sha256"],
                    providers=providers,
                    **context,
                )
            matched.append(name)
    can_probe = all(rules[entry]["probe_build"] for entry in entries)
    if matched and not can_probe:
        return outcome(
            "existing_backend",
            "requested entries were not tested together with these providers",
            provider_profiles=matched,
            providers=providers,
            **context,
        )
    return outcome(
        "unknown",
        "unmeasured entry and provider combination",
        providers=providers,
        candidate_for_isolated_test=can_probe,
        **context,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--stage",
        type=Path,
        required=True,
        help="APK lib/arm64-v8a staging directory",
    )
    parser.add_argument(
        "--probe-build",
        action="store_true",
        help="permit designated probe entries with unmeasured providers, for isolated construction only",
    )
    parser.add_argument("module", type=Path)
    parser.add_argument(
        "entry",
        nargs="+",
        help="exact exported functions; every requested entry must pass",
    )
    args = parser.parse_args()
    try:
        policy = json.loads((HERE / "policy.json").read_text())
        result = decide(args.module, args.entry, args.stage, policy)
    except UnknownImage as exc:
        result = outcome("unknown", str(exc))
    except (OSError, ValueError) as exc:
        result = outcome("error", str(exc))
    print(json.dumps({"schema": 1, **result}, sort_keys=True))
    if args.probe_build and result.get("candidate_for_isolated_test"):
        return 0
    return RC[result["decision"]]


if __name__ == "__main__":
    raise SystemExit(main())
