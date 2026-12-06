"""Discriminating checks for the JNI audit log verifier."""

import contextlib
import io
import tempfile
import unittest
from pathlib import Path

from verify_zstd_jni_audit import verify


def native(path, op, role, base, pos=3, pinned=None, guarded=False):
    ref = 0x1234
    if pinned is None:
        pinned = base
    release = pinned if path == "critical" else 0
    release_ref = ref if path == "critical" else 0
    mode = 2 if role == "src" else 0
    if path == "direct":
        mode = -1
    return (
        f"ZSTD_JNI_AUDIT path={path} op={op} role={role} tid=1 call=1 ref=0x{ref:016x} "
        f"pinned=0x{pinned:016x} before=0x{base:016x} effective=0x{base + pos:016x} "
        f"after=0x{base:016x} released=0x{release:016x} released_ref=0x{release_ref:016x} "
        f"requested=0x{release:016x} requested_ref=0x{release_ref:016x} "
        f"guard_allocation=0x{base - 64 if guarded else 0:016x} guarded_copy={int(guarded)} "
        f"tag8=0x{base >> 56:02x} high16=0x{base >> 48:04x} "
        f"low56=0x{base & 0x00FFFFFFFFFFFFFF:014x} low48=0x{base & 0x0000FFFFFFFFFFFF:012x} "
        f"limit=32 pos={pos} after_pos=9 length=64 copy={0 if path == 'critical' else -1} "
        f"mode={mode} called=1 invalid=0\n"
    )


def sample():
    a, b = 0xB400000000001000, 0xB400000000002000
    lines = []
    for op in ("compress", "decompress"):
        for ident, base in ((1, a), (2, b)):
            lines.append(
                f"PTR_AUDIT phase=fixture-pre-jni tid=1 id={ident} offset=3 "
                f"expected=0x{base:016x} actual=0x{base:016x}\n"
            )
        for role, base in (
            ("src-pre", a),
            ("dst-pre", b),
            ("src", a),
            ("dst", b),
            ("src-jni", a),
            ("dst-jni", b),
        ):
            lines.append(native("direct", op, role, base))
        for ident, base in ((2, b), (1, a)):
            lines.append(
                f"PTR_AUDIT phase=fixture-post-jni tid=1 id={ident} offset=3 "
                f"expected=0x{base:016x} actual=0x{base:016x}\n"
            )
    for op in ("compress", "decompress"):
        lines.extend(
            (native("critical", op, "src", a), native("critical", op, "dst", b))
        )
    for op in ("endStream", "flushStream"):
        lines.append(native("critical", op, "dst", b))
    return lines


class VerifyAudit(unittest.TestCase):
    def run_log(self, lines, mode=None):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "native.log"
            path.write_text("".join(lines))
            with contextlib.redirect_stdout(io.StringIO()):
                verify(path, mode)

    def test_valid(self):
        self.run_log(sample(), "raw")

    def test_guarded_copy(self):
        lines = sample()
        for i, line in enumerate(lines):
            if "path=critical" in line:
                row = dict(item.split("=", 1) for item in line.split()[1:])
                pinned = int(row["pinned"], 0)
                work = 0x0000001230000000 + (pinned & 0xFFFF)
                lines[i] = native(
                    "critical",
                    row["op"],
                    row["role"],
                    work,
                    pinned=pinned,
                    guarded=True,
                )
        self.run_log(lines, "copy")
        with self.assertRaisesRegex(
            AssertionError, "expected critical mode raw"
        ):
            self.run_log(lines, "raw")

    def test_guest_tag_changed(self):
        lines = sample()
        lines[2] = native("direct", "compress", "src-pre", 0xB500000000001000)
        with self.assertRaisesRegex(AssertionError, "no matching active host"):
            self.run_log(lines)

    def test_release_reference_changed(self):
        lines = sample()
        for i, line in enumerate(lines):
            if "path=critical" in line:
                lines[i] = line.replace(
                    "released_ref=0x0000000000001234",
                    "released_ref=0x0000000000001235",
                )
                break
        with self.assertRaisesRegex(AssertionError, "pin/release mismatch"):
            self.run_log(lines)

    def test_incomplete_logs_fail(self):
        with self.assertRaises(AssertionError):
            self.run_log(
                [line for line in sample() if "path=critical" not in line]
            )

    def test_bounds_fail(self):
        lines = sample()
        for i, line in enumerate(lines):
            if "path=critical" in line:
                lines[i] = line.replace("limit=32", "limit=65")
                break
        with self.assertRaisesRegex(AssertionError, "bounds mismatch"):
            self.run_log(lines)


if __name__ == "__main__":
    unittest.main()
