#!/usr/bin/env python3
"""Compare static DRAM, IRAM and flash bytes in two ESP-IDF build directories.

Reads firmware.elf (also inside build/ or .pioenvs/<node>/). Flash is the sum
of allocated PROGBITS and INIT_ARRAY/FINI_ARRAY/PREINIT_ARRAY sections;
initialized RAM therefore counts in both RAM and flash. DRAM includes data, bss and noinit;
IRAM includes vectors, text and any IRAM data/bss. Linker end/heap markers and
padding dummy sections are excluded. RTC RAM and runtime heap/stack usage are outside
these static internal-RAM totals. C6 DRAM and IRAM share physical SRAM.
No thresholds: deltas always exit 0; missing/invalid inputs exit 2.
The Markdown table is printed and appended to GITHUB_STEP_SUMMARY when set.
"""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import sys

from elftools.common.exceptions import ELFError
from elftools.elf.elffile import ELFFile


@dataclass(frozen=True)
class Sizes:
    machine: str
    dram: int
    iram: int
    flash: int


def read_sizes(directory):
    candidates = sorted(directory.rglob("firmware.elf"))
    if len(candidates) != 1:
        raise ValueError(
            f"{directory}: expected one firmware.elf, found {len(candidates)}"
        )
    dram = iram = flash = 0
    with candidates[0].open("rb") as source:
        elf = ELFFile(source)
        machine = elf["e_machine"]
        if elf.elfclass != 32 or machine not in ("EM_RISCV", "EM_XTENSA"):
            raise ValueError(
                f"{candidates[0]}: expected ESP32 ELF32 (RISC-V or Xtensa)"
            )
        for section in elf.iter_sections():
            if not section["sh_flags"] & 2:  # SHF_ALLOC
                continue
            size = section["sh_size"]
            name = section.name
            if section["sh_type"] in (
                "SHT_PROGBITS",
                "SHT_INIT_ARRAY",
                "SHT_FINI_ARRAY",
                "SHT_PREINIT_ARRAY",
            ):
                flash += size
            if re.fullmatch(r"\.dram\d+\.(data|bss|noinit)(\..*)?|\.noinit", name):
                dram += size
            elif re.fullmatch(r"\.iram\d+\.(vectors|text|data|bss)(\..*)?", name):
                iram += size
    if not dram or not iram or not flash:
        raise ValueError(f"{candidates[0]}: missing DRAM, IRAM or flash sections")
    return Sizes(machine, dram, iram, flash)


def table(base, head, label):
    if base.machine != head.machine:
        raise ValueError(f"ELF architectures differ: {base.machine} vs {head.machine}")
    label = label.replace("|", "\\|").replace("\n", " ").replace("\r", " ")
    lines = [
        "| Config | Region | Base (B) | Head (B) | Delta (B) |",
        "|---|---|---:|---:|---:|",
    ]
    for name in ("dram", "iram", "flash"):
        before, after = getattr(base, name), getattr(head, name)
        lines.append(
            f"| {label} | {name.upper()} | {before} | {after} | {after - before:+d} |"
        )
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("head", type=Path)
    parser.add_argument("--label", default="firmware")
    args = parser.parse_args(argv)
    try:
        report = table(read_sizes(args.base), read_sizes(args.head), args.label)
        print(report, end="")
        if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
            with Path(summary).open("a", encoding="utf-8") as output:
                output.write("\n" + report)
    except (OSError, ValueError, ELFError) as error:
        parser.exit(2, f"size-delta: {error}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
