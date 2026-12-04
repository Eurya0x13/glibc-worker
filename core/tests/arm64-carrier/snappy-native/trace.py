"""Compare translated AArch64 instructions with the pinned Snappy ELF."""

import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
output = (root / "qemu.stdout").read_text()
elf = (root / "snappy-disassembly.txt").read_text()
bases = {
    int(value, 16)
    for value in re.findall(
        r"^snappy base=(0x[0-9a-f]+) ", output, re.MULTILINE
    )
}
if not bases or "RESULT=PASS" not in output:
    raise SystemExit("Missing successful consumer run or module addresses")

register_pcs = {
    int(value, 16)
    for value in re.findall(r"^\s*([0-9a-f]+):.*\b[wx]18\b", elf, re.MULTILINE)
}
if register_pcs != {0x15FF4, 0x15FFC, 0x16010}:
    raise SystemExit(f"Unexpected fixed-ELF x18 inventory: {register_pcs}")

prefix = "Java_org_xerial_snappy_SnappyNative_"
entries = {
    int(value, 16)
    for value in re.findall(
        r"^([0-9a-f]+) <"
        + prefix
        + r"(?:rawUncompress__JJJ|isValidCompressedBuffer__JJJ|uncompressedLength__JJ)@@Base>:",
        elf,
        re.MULTILINE,
    )
}
if len(entries) != 3:
    raise SystemExit("Missing fixed-ELF JNI entry addresses")

translated = set()
cursor = None
for line in (root / "snappy-qemu.trace").read_text().splitlines():
    match = re.match(r"^(0x[0-9a-f]+):", line)
    if match:
        cursor = int(match[1], 16)
        translated.add(cursor)
    elif line.startswith("OBJD-T: "):
        # Builds without QEMU's ARM disassembler emit contiguous chunks of
        # raw bytes. AArch64 instructions are four bytes.
        if cursor is None:
            raise SystemExit("Raw instructions without a start address")
        length = len(bytes.fromhex(line.removeprefix("OBJD-T: ")))
        if length % 4:
            raise SystemExit("Partial AArch64 instruction in trace")
        translated.update(range(cursor, cursor + length, 4))
        cursor += length

for base in bases:
    if any(base + entry not in translated for entry in entries):
        raise SystemExit("QEMU did not record all three original JNI entries")
    hits = [hex(pc) for pc in register_pcs if base + pc in translated]
    if hits:
        raise SystemExit(f"Translated platform-register instructions: {hits}")
print(
    f"QEMU snappy: 3 JNI entries traced, 0/3 x18 instructions translated; mappings={len(bases)}"
)
