"""Check the linked AArch64 Guest libc and its separately compiled caller."""

import argparse
import re
import subprocess
from pathlib import Path


def run(tool, *arguments):
    return subprocess.check_output(
        ["aarch64-linux-gnu-" + tool, *arguments], text=True
    )


def symbol_ranges(libc):
    ranges = {}
    for line in run("nm", "-S", "--defined-only", libc).splitlines():
        fields = line.split()
        if len(fields) == 4:
            start, size, _, name = fields
            ranges[name] = (int(start, 16), int(size, 16))
    return ranges


def disassemble(libc, ranges, symbol):
    start, size = ranges[symbol]
    return run(
        "objdump",
        "-d",
        "--no-show-raw-insn",
        f"--start-address={start}",
        f"--stop-address={start + size}",
        libc,
    )


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("libc", type=Path, help="unstripped advanced GNU libc")
    parser.add_argument("dso", type=Path, help="GNU DSO containing the probe")
    parser.add_argument("--before", type=Path, help="unpatched advanced libc")
    args = parser.parse_args()

    undefined = run("readelf", "--dyn-syms", "--wide", args.dso)
    for name in ("strtol", "uselocale", "__errno_location"):
        require(
            re.search(r"\bUND\s+" + name + r"@GLIBC_2\.17\b", undefined),
            f"Missing historical GNU import {name}",
        )
    require(
        re.search(r"\bUND\s+__isoc23_strtol@GLIBC_2\.38\b", undefined),
        "Missing C23 GNU import",
    )

    if args.before:
        old = disassemble(args.before, symbol_ranges(args.before), "strtol")
        require(
            "tpidr_el0" in old and "<__gw_trial_tp>" not in old,
            "Expected the control libc to read the physical TP directly",
        )
        print("Original strtol", old, sep="\n")

    table = symbol_ranges(args.libc)
    for name in (
        "strtol",
        "__isoc23_strtol",
        "__errno_location",
        "__uselocale",
    ):
        code = disassemble(args.libc, table, name)
        require("<__gw_trial_tp>" in code, f"No logical TP lookup in {name}")
        require(
            not re.search(r"\bmsr\s+tpidr_el0", code),
            f"Unexpected physical TP write in {name}",
        )
        print(name, code, sep="\n")

    code = disassemble(args.libc, table, "____strtol_l_internal")
    lines = [line for line in code.splitlines() if "<__errno_location>" in line]
    require(lines, "The number parser did not use the patched errno accessor")
    require(
        "tpidr_el0" not in code, "Unexpected TP access in the number parser"
    )
    print("GNU parser errno branches", *lines, sep="\n")


if __name__ == "__main__":
    main()
