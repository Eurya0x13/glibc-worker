"""Match QEMU guest futex syscalls to actual mutex addresses and kernel TIDs."""

import re
import sys
from collections import Counter
from pathlib import Path

output, trace = (Path(arg).read_text() for arg in sys.argv[1:])
expected = Counter()
for first, second, addr in re.findall(
    r"^mutex first_tid=(\d+) second_tid=(\d+) owner_tid=\d+ lock_word=(0x[0-9a-f]+) ",
    output,
    re.MULTILINE,
):
    for tid in (first, second):
        expected[int(tid), int(addr, 16)] += 1

# Multiple QEMU threads may interleave lines, including syscall return values.
# Match syscall arguments; the DSO separately checks the acquired lock state.
seen = Counter()
for tid, addr, op, val in re.findall(
    r"(\d+) futex\((0x[0-9a-f]+),FUTEX_PRIVATE_FLAG\|FUTEX_(WAIT|WAKE),(\d+),",
    trace,
):
    if (op, val) in (("WAIT", "2"), ("WAKE", "1")):
        seen[int(tid), int(addr, 16), op] += 1

if not expected:
    raise SystemExit("Missing mutex addresses in the fixture output")
for (tid, addr), count in expected.items():
    for op in ("WAIT", "WAKE"):
        if seen[tid, addr, op] < count:
            raise SystemExit(f"Missing {op}: tid={tid} mutex={addr:#x}")

print(f"Matched private futex WAIT and WAKE for {sum(expected.values())} turns")
