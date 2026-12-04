"""Compare object and final-image TLS relocations and keep the instructions."""

import json
import os
import re
import subprocess
import tempfile
from pathlib import Path

CC = "aarch64-linux-gnu-gcc"
HERE = Path(__file__).resolve().parent


def run(*args):
    return subprocess.check_output(
        args, text=True, env={**os.environ, "LC_ALL": "C"}
    )


def relocs(path):
    return sorted(
        set(re.findall(r"\bR_AARCH64_TLS\w+", run("readelf", "-rW", path)))
    )


def row(label, obj, image):
    dis = run(
        "aarch64-linux-gnu-objdump", "-dr", "--disassemble=address", image
    )
    code = [
        line.split("\t", 2)[2].strip()
        for line in dis.splitlines()
        if "\t" in line and re.match(r"\s*[a-f0-9]+:", line)
    ]
    return {
        "case": label,
        "object": relocs(obj),
        "image": relocs(image),
        "address": code,
    }


def build(tmp):
    src = tmp / "model.c"
    src.write_text("__thread int cell;\nint *address(void) { return &cell; }\n")
    rows = []
    for label, model, dialect in [
        ("traditional GD", "global-dynamic", "trad"),
        ("C local-dynamic request", "local-dynamic", "trad"),
        ("TLSDESC", "global-dynamic", "desc"),
        ("IE", "initial-exec", "desc"),
        ("LE", "local-exec", "desc"),
        ("explicit LD", None, None),
    ]:
        obj, image = tmp / "model.o", tmp / "model.elf"
        if model:
            run(
                CC,
                "-fPIC",
                "-O2",
                "-ftls-model=" + model,
                "-mtls-dialect=" + dialect,
                "-c",
                src,
                "-o",
                obj,
            )
        else:
            run(CC, "-c", HERE / "local-dynamic.S", "-o", obj)
        mode = (
            ["-nostartfiles", "-pie", "-Wl,-e,address"]
            if model == "local-exec"
            else ["-shared"]
        )
        run(CC, *mode, obj, "-o", image)
        rows.append(row(label, obj, image))

    # The same input object declares its cell in another translation unit.
    # Choose whether the provider is linked into the executable or a DSO.
    src.write_text(
        "extern __thread int cell;\nint *address(void) {return &cell;}\n"
    )
    obj = tmp / "reference.o"
    run(CC, "-O2", "-fPIC", "-mtls-dialect=desc", "-c", src, "-o", obj)
    src.write_text("__thread int cell;\n")
    provider = tmp / "libprovider.so"
    run(CC, "-fPIC", "-shared", src, "-o", provider)
    for label, definition in [
        ("TLSDESC to LE", src),
        ("TLSDESC to IE", provider),
    ]:
        image = tmp / "reference.elf"
        run(
            CC,
            "-nostartfiles",
            "-pie",
            "-Wl,-e,address",
            obj,
            definition,
            "-o",
            image,
        )
        rows.append(row(label, obj, image))
    return rows


with tempfile.TemporaryDirectory() as name:
    rows = build(Path(name))
names = {r["case"]: r["image"] for r in rows}
assert names["TLSDESC"] == ["R_AARCH64_TLSDESC"]
assert names["explicit LD"] == ["R_AARCH64_TLS_DTPMOD64"]
assert names["traditional GD"] == [
    "R_AARCH64_TLS_DTPMOD64",
    "R_AARCH64_TLS_DTPREL64",
]
assert names["TLSDESC to IE"] == names["IE"] == ["R_AARCH64_TLS_TPREL64"]
assert names["TLSDESC to LE"] == names["LE"] == []
print(
    json.dumps(
        {
            "cc": run(CC, "-dumpfullversion").strip(),
            "ld": run("aarch64-linux-gnu-ld", "--version").splitlines()[0],
            "cases": rows,
        },
        indent=2,
    )
)
