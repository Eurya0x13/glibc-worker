import argparse
import hashlib
import io
import re
import struct
from pathlib import Path
from zipfile import ZIP_STORED, ZipFile

SOURCE = "com.eurya0x13.bamboo.launcher"
TARGET = "com.eurya0x13.bamboo.qauncher"
BASE_SHA256 = "bfe051a1ee58df47e843f711c1378b3845b14b9703e2faeb2b7182834424289f"
BRIDGE_JAR = "assets/game/glibc-worker-native.jar"
LIB = "lib/arm64-v8a/"


def get32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def put32(data, offset, value):
    struct.pack_into("<I", data, offset, value)


def retarget_manifest(raw):
    (header_size,) = struct.unpack_from("<H", raw, 2)
    pool = bytearray(raw[header_size:])
    kind, size, length, count, styles, flags, strings, style_start = (
        struct.unpack_from("<HHIIIIII", pool)
    )
    assert kind == 1 and not styles and not style_start
    body = bytearray(pool[strings:length])
    extra_offsets = []
    codec = "utf-8" if flags & 256 else "utf-16le"

    def encoded(name):
        data = name.encode(codec)
        if flags & 256:
            return bytes([len(name), len(data)]) + data + b"\0"
        return struct.pack("<H", len(name)) + data + b"\0\0"

    assert body.count(encoded(SOURCE)) == 1
    body = bytearray(body.replace(encoded(SOURCE), encoded(TARGET)))
    for name in (".LauncherActivity", ".RoomService"):
        old = encoded(name)
        (index,) = (
            i
            for i in range(count)
            if body[get32(pool, size + 4 * i) :].startswith(old)
        )
        extra_offsets.append((index, len(body)))
        body.extend(encoded(SOURCE + name))

    offsets = bytearray(pool[:strings])
    for index, value in extra_offsets:
        put32(offsets, size + 4 * index, value)
    body.extend(b"\0" * ((-len(body)) % 4))
    put32(offsets, 4, len(offsets) + len(body))
    put32(offsets, 16, flags & ~1)

    xml = bytearray(raw[:header_size]) + offsets + body + pool[length:]
    put32(xml, 4, len(xml))
    return xml


def updated_jar(original, bridge):
    output = io.BytesIO()
    with ZipFile(io.BytesIO(original)) as src, ZipFile(output, "w") as dst:
        name = "dev/bamboo/game/GlibcWorker.class"
        assert name in src.namelist()
        for info in src.infolist():
            dst.writestr(
                info,
                bridge.read_bytes()
                if info.filename == name
                else src.read(info),
            )
    return output.getvalue()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("base", type=Path)
    parser.add_argument("experiment", type=Path)
    parser.add_argument("bridge_dir", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    with args.base.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != BASE_SHA256:
            parser.error("expected the pinned BambooLauncher validation APK")

    with (
        ZipFile(args.experiment) as exp,
        ZipFile(args.base) as base,
        ZipFile(args.out, "w") as out,
    ):
        additions = {
            entry: exp.read(entry)
            for entry in exp.namelist()
            if re.fullmatch(
                LIB + r"lib(?:embeddedload|gw_.+|trial_.+)\.so", entry
            )
        }
        additions[LIB + "libgw_bamboo_experiment.so"] = (
            args.bridge_dir / "libgw_bamboo_experiment.so"
        ).read_bytes()
        assert BRIDGE_JAR in base.namelist()
        for info in base.infolist():
            name = info.filename
            if name.startswith("META-INF/") or name in additions:
                continue
            data = base.read(info)
            if name == "AndroidManifest.xml":
                data = retarget_manifest(data)
            elif name == BRIDGE_JAR:
                data = updated_jar(
                    data, args.bridge_dir / "dev/bamboo/game/GlibcWorker.class"
                )
            out.writestr(info, data)
        for name, data in additions.items():
            out.writestr(name, data, compress_type=ZIP_STORED)


if __name__ == "__main__":
    main()
