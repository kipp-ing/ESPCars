#!/usr/bin/env python3
"""Check direct call paths from can_gateway ISR entry points in an ESP-IDF ELF.

This function-level scan covers statically resolved calls and tail transfers.
It cannot verify dynamic dispatch, ROM callee bodies, or ISR data placement.

objdump disassembles linearly, so on Xtensa a padding byte or literal after a
jump can desynchronise it into bogus instructions until it realigns. A direct
transfer into the middle of another function's body, decoded within a few
bytes after an unconditional jump or return, is such an artifact: compiled code
only calls function entries. Those edges are counted and printed as a note, not
reported as calls. A mid-function target anywhere else is still checked.
"""

from __future__ import annotations

import argparse
from collections import defaultdict, deque
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shutil
import subprocess

GATEWAY = "esphome::can_gateway::"
CALLBACK = re.compile(r"on_(?:rx_done|tx_done|state_change|error)_cb\(")
SECTION = re.compile(r"\s*\d+\s+(\S+)\s+([\da-f]+)\s+([\da-f]+)\s")
FUNCTION = re.compile(r"^([\da-f]+) <(.+)>:$")
INSTRUCTION = re.compile(r"^\s*([\da-f]+):\s+(?:[\da-f]+\s+)+([\w.]+)\s*(.*)$")
TARGET = re.compile(r"(?:^|[,#]\s*)(?:0x)?([\da-f]+)(?:\s+<(.+)>)?$")
LITERAL = re.compile(r"(a\d+),.*?\s+\((?:0x)?([\da-f]+)(?:\s+<(.+)>)?\)")
CALL = re.compile(r"(?:c\.)?jalr?|call(?:x)?(?:0|4|8|12)")
TAIL = {"j", "jr", "c.j", "c.jr", "jx"}
# Unconditional transfers after which padding or literals may follow in a body.
BARRIER = {"j", "jx", "ret", "ret.n", "retw", "retw.n"}
# Bytes after a barrier within which a bogus decoded call counts as desync.
DESYNC_WINDOW = 16


@dataclass(frozen=True)
class Edge:
    site: int
    address: int | None
    symbol: str
    after_barrier: bool = False


@dataclass(frozen=True)
class Finding:
    site: int
    address: int
    chain: tuple[str, ...]


def find_objdump(elf: Path) -> str:
    with elf.open("rb") as stream:
        header = stream.read(20)
    if len(header) < 20 or header[:4] != b"\x7fELF" or header[5] not in (1, 2):
        raise ValueError(f"{elf}: invalid ELF header")
    machine = int.from_bytes(header[18:20], "little" if header[5] == 1 else "big")
    names = {
        94: ("xtensa-esp32-elf-objdump", "xtensa-esp-elf-objdump"),
        243: ("riscv32-esp-elf-objdump",),
    }.get(machine)
    if names is None:
        raise ValueError(f"{elf}: unsupported ELF machine {machine}")
    caches = [
        Path("~/.esphome-idf"),
        Path("~/Library/Caches/esphome/idf/tools"),
    ]
    if prefix := os.environ.get("ESPHOME_ESP_IDF_PREFIX"):
        caches.insert(0, Path(prefix))
    for cache in caches:
        for name in names:
            for candidate in sorted(
                cache.expanduser().rglob(f"bin/{name}"), reverse=True
            ):
                if os.access(candidate, os.X_OK):
                    return str(candidate)
    for name in names:
        if path := shutil.which(name):
            return path
    raise ValueError(f"could not find {' or '.join(names)}; specify --objdump")


def parse_sections(headers: str) -> dict[str, range]:
    sections = {}
    for line in headers.splitlines():
        if match := SECTION.match(line):
            name, size, start = match.groups()
            address = int(start, 16)
            sections[name] = range(address, address + int(size, 16))
    return sections


def parse_disassembly(disassembly: str) -> tuple[dict[int, str], dict[int, list[Edge]]]:
    symbols = {}
    edges = defaultdict(list)
    caller = None
    literal = None
    barrier = None
    for line in disassembly.splitlines():
        if line.startswith("Disassembly of section"):
            caller = None
            literal = None
            barrier = None
        if function := FUNCTION.match(line):
            address, symbol = function.groups()
            caller = int(address, 16)
            symbols[caller] = symbol
            literal = None
            barrier = None
            continue
        if caller is None or not (instruction := INSTRUCTION.match(line)):
            continue
        address_text, mnemonic, operands = instruction.groups()
        site = int(address_text, 16)
        after_barrier = barrier is not None and site - barrier <= DESYNC_WINDOW
        if mnemonic in BARRIER:
            barrier = site
        previous_literal, literal = literal, None
        if mnemonic == "l32r" and (match := LITERAL.fullmatch(operands)):
            register, address, symbol = match.groups()
            literal = (site, register, int(address, 16), symbol or "")
        if mnemonic not in TAIL and not CALL.fullmatch(mnemonic):
            continue
        # Xtensa l32r is three bytes. Resolve only an adjacent call using its register.
        if mnemonic.startswith("callx") and previous_literal is not None:
            load_site, register, address, symbol = previous_literal
            if site == load_site + 3 and operands.strip() == register:
                edges[caller].append(Edge(site, address, symbol))
                continue
        register_branch = mnemonic.startswith("callx") or mnemonic in {
            "jalr",
            "c.jalr",
            "jr",
            "c.jr",
            "jx",
        }
        target = (
            TARGET.search(operands) if not register_branch or "#" in operands else None
        )
        if target:
            address, symbol = target.groups()
            # A jump to a local label is control flow within the current body.
            if (
                (mnemonic in TAIL or operands.startswith("zero,"))
                and symbol
                and symbol.removeprefix(symbols[caller]).startswith("+0x")
            ):
                continue
            edges[caller].append(
                Edge(site, int(address, 16), symbol or "", after_barrier)
            )
        elif register_branch and operands.replace(" ", "") not in {
            "ra",
            "zero,0(ra)",
            "zero,ra,0",
        }:
            # GNU objdump can spell a return as jalr zero,0(ra).
            edges[caller].append(Edge(site, None, operands))
    return symbols, edges


def check_calls(
    headers: str, disassembly: str
) -> tuple[list[Finding], list[Finding], list[tuple[str, int]], list[Finding]]:
    """Return flash calls, ROM calls, unresolved (caller, site) pairs and
    direct transfers into another function's body (disassembly desync)."""
    sections = parse_sections(headers)
    iram = [
        addresses
        for name, addresses in sections.items()
        if name.startswith(".iram") and addresses
    ]
    flash = [
        addresses
        for name, addresses in sections.items()
        if name.startswith((".flash", ".irom", ".drom"))
    ]
    if not iram or not flash:
        raise ValueError("expected IRAM and flash section headers in an ESP-IDF ELF")
    iram_start = min(section.start for section in iram)
    symbols, edges = parse_disassembly(disassembly)
    roots = [
        address
        for address, symbol in symbols.items()
        if symbol == "__wrap_xTimerPendFunctionCallFromISR"
        or (
            symbol.startswith(GATEWAY)
            and (
                CALLBACK.match(symbol.removeprefix(GATEWAY))
                or any(address in section for section in iram)
            )
        )
    ]
    if not roots:
        raise ValueError("no can_gateway ISR roots found in disassembly")

    # A root that is itself in flash faults before it calls anything.
    findings = [
        Finding(address, address, (symbols[address],))
        for address in roots
        if any(address in section for section in flash)
    ]
    rom_calls = []
    unresolved = []
    desync = []
    queue = deque((address, (symbols[address],)) for address in roots)
    visited = set(roots)
    while queue:
        caller, chain = queue.popleft()
        for edge in edges.get(caller, ()):
            if edge.address is None:
                unresolved.append((symbols[caller], edge.site))
                continue
            symbol = symbols.get(edge.address, edge.symbol or f"{edge.address:#x}")
            # inject() returns from ISR context before reaching this task-only body.
            if symbols[caller].startswith(
                f"{GATEWAY}GatewayPort::inject("
            ) and symbol.startswith(f"{GATEWAY}GatewayPort::inject_task_("):
                continue
            path = (*chain, symbol)
            if (
                edge.after_barrier
                and edge.address not in symbols
                and "+0x" in edge.symbol
            ):
                desync.append(Finding(edge.site, edge.address, path))
                continue
            if any(edge.address in section for section in flash):
                findings.append(Finding(edge.site, edge.address, path))
            elif (
                edge.address < iram_start or 0x40000000 <= edge.address < 0x40060000
            ) and not any(edge.address in section for section in sections.values()):
                rom_calls.append(Finding(edge.site, edge.address, path))
                continue
            if edge.address in symbols and edge.address not in visited:
                visited.add(edge.address)
                queue.append((edge.address, path))
    return findings, rom_calls, unresolved, desync


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--objdump", help="path to the target toolchain's objdump")
    parser.add_argument(
        "--verbose", action="store_true", help="list ROM calls and unresolved sites"
    )
    args = parser.parse_args()
    try:
        objdump = args.objdump or find_objdump(args.elf)
        headers = subprocess.check_output([objdump, "-h", str(args.elf)], text=True)
        disassembly = subprocess.check_output(
            [objdump, "-d", "-C", str(args.elf)], text=True
        )
        findings, rom_calls, unresolved, desync = check_calls(headers, disassembly)
    except (OSError, ValueError, subprocess.CalledProcessError) as err:
        parser.exit(2, f"{parser.prog}: {err}\n")
    for finding in findings:
        chain = " → ".join(finding.chain)
        if len(finding.chain) == 1:
            print(f"ISR root in flash at {finding.address:#x}: {chain}")
        else:
            print(f"Flash call at {finding.site:#x} to {finding.address:#x}: {chain}")
    if args.verbose:
        print(f"{len(rom_calls)} reachable ROM call(s)")
        for call in rom_calls:
            chain = " → ".join(call.chain)
            print(f"ROM call at {call.site:#x} to {call.address:#x}: {chain}")
        for caller, site in unresolved:
            print(f"Unresolved indirect call at {site:#x}: {caller}")
        for call in desync:
            chain = " → ".join(call.chain)
            print(
                f"Mid-function target at {call.site:#x} to {call.address:#x}: {chain}"
            )
    if desync:
        print(
            f"Note: {len(desync)} mid-function target(s) skipped (disassembly desync)"
        )
    if unresolved:
        print(f"Note: {len(unresolved)} unresolved indirect call(s)")
    print(f"{len(findings)} reachable flash call(s)")
    return int(bool(findings))


if __name__ == "__main__":
    raise SystemExit(main())
