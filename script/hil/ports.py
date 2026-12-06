#!/usr/bin/env python3
"""Enumerate the HIL bench by identity, not by port path.

Port paths are not stable. They change when a board resets, when esptool drops
it into the bootloader, and when anything upstream on the hub re-enumerates —
`tests/hil/HIL.md` has already drifted twice. Never cache them; run this instead.

Two stable identifiers are available without touching the board:

  MAC       ESP32 native-USB (USB-JTAG/serial) devices report their MAC as the
            USB serial number, so the identity is readable straight from the
            descriptor. No reset, no bootloader, no flash.
  LOCATION  the physical hub-port path (e.g. 2-1.4.3). Stable until the cable
            is physically moved to a different socket.

Mr. Purple is a CP2102 bridge, not native USB, so he has no MAC in his
descriptor — he reports serial "0001" and is matched on that plus his VID:PID.

Usage:
    script/hil/ports.py                 # table of everything attached
    script/hil/ports.py purple          # confirm chip MAC, print port, or refuse
    script/hil/ports.py --json          # machine-readable
"""

import argparse
import json
import re
import subprocess
import sys

import bench_lock
from serial.tools import list_ports

# Binding cast: tests/hil/HIL.md. Descriptor reads never reset a board.
KNOWN_MACS = {
    "A0:F2:62:45:E0:C0": "cyan",
    "14:C1:9F:8B:24:FC": "yellow",
    "94:B9:7E:E4:80:C0": "purple",
    "DC:54:75:E1:B2:8C": "white",
    # esp_timing's own dev boards (bench contract, docs/PLAN-robustness.md):
    # owned by the esp_timing session, never a target of these scripts.
    # timing-c5 differs from Yellow only in the last byte: match full MACs.
    "14:C1:9F:8B:24:DC": "timing-c5",
    "AC:EB:E6:D4:00:CC": "timing-c6",
}
FOREIGN_MACS = {
    "F0:F5:BD:0E:DD:50": "foreign-green",
    "20:6E:F1:0A:D1:E0": "foreign-orange",
}
KNOWN_BRIDGES = {(0x10C4, 0xEA60, "0001"): "purple"}
PURPLE_MAC = "94:B9:7E:E4:80:C0"
REAR_HUB = "2-1.4.4.3."
CHIPS = {"cyan": "esp32c6", "yellow": "esp32c5", "purple": "esp32"}
ROLES = {
    "cyan": "ring owner, bus0 segA / bus1 segC, LIN master, 12V PD sink, rig supply",
    "yellow": "OBDC5 sample 2: can1 segA / can2 segB, USB power, AWAKE GPIO9",
    "purple": "TWAI segB / MCP2515 segC, LIN0 slave; bridge candidate until MAC checked",
    "white": "esp_timing S3 — never flash or reset",
    "timing-c5": "esp_timing C5 — never flash or reset",
    "timing-c6": "esp_timing C6 — never flash or reset",
    **dict.fromkeys(FOREIGN_MACS.values(), "FOREIGN — never flash or reset"),
}


def resolve_board(want, boards=None):
    """Resolve a unique owned CAN board by name, MAC or path; fail closed.

    Resolve before EVERY mutation, including reset/probe. In particular a raw
    --port never bypasses the foreign/unknown/registered-only guard.
    """
    boards = enumerate_boards() if boards is None else boards
    matches = [
        b
        for b in boards
        if want.lower()
        in (str(b.get("name", "")).lower(), b["port"].lower(), b["mac"].lower())
    ]
    if len(matches) != 1:
        raise ValueError(f"{want}: expected one identity, found {len(matches)}")
    board = matches[0]
    name = board["name"]
    if board["mac"] in FOREIGN_MACS or name not in CHIPS:
        raise ValueError(
            f"{want}: foreign, unknown or registered-only — never flash or reset"
        )
    if name == "purple":
        # Factory serial 0001 alone is NOT an identity. Do not probe a different
        # hub or sweep CP210x ports trying to find him.
        candidates = [b for b in boards if b["name"] == "purple"]
        if (
            len(candidates) != 1
            or not board["location"].startswith(REAR_HUB)
            or board.get("vid_pid") != "0x10c4:0xea60"
            or board.get("usb_serial") != "0001"
        ):
            raise ValueError(
                "purple: ambiguous bridge or not on the rear rig hub; no reset permitted"
            )
    elif KNOWN_MACS.get(board["mac"]) != name:
        raise ValueError(f"{want}: descriptor MAC does not match")
    return board


def mutation_board(want, boards=None):
    """Authorize mutation; verify Purple's chip MAC on his one rear-hub bridge.

    Only that explicitly selected bridge is reset into ROM. No other board is
    opened or reset. A failed/mismatched read authorizes no upload.
    """
    bench_lock.precheck([want])
    board = resolve_board(want, boards)
    bench_lock.require_held(board["name"])
    if board["name"] == "purple":
        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "esptool",
                "--chip",
                "esp32",
                "--port",
                board["port"],
                "--after",
                "hard-reset",
                "read-mac",
            ],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        macs = re.findall(r"MAC:\s*([0-9a-f:]{17})", result.stdout, re.IGNORECASE)
        if result.returncode or PURPLE_MAC not in [mac.upper() for mac in macs]:
            raise ValueError("purple: chip MAC not confirmed; refusing flash/reset")
        board = {**board, "mac": PURPLE_MAC, "chip_confirmed": True}
    return board


def enumerate_boards():
    """Return one dict per attached board, best-effort identified."""
    out = []
    for p in sorted(list_ports.comports(), key=lambda x: x.device):
        vid, pid = p.vid or 0, p.pid or 0
        serial = p.serial_number or ""
        # Espressif native USB-JTAG/serial: VID 0x303a, serial *is* the MAC.
        if vid == 0x303A:
            mac = serial.upper()
            name = KNOWN_MACS.get(mac) or FOREIGN_MACS.get(mac)
        else:
            mac = ""
            name = KNOWN_BRIDGES.get((vid, pid, serial))
            if name is None:
                # Not a board we know and not an ESP - skip Bluetooth etc.
                if vid == 0 or "Bluetooth" in p.device or "debug-console" in p.device:
                    continue
                if vid != 0x10C4:  # CP210x is the only bridge on this bench
                    continue
        out.append(
            {
                "name": name,
                "port": p.device,
                "mac": mac,
                "location": p.location or "",
                "vid_pid": f"{vid:#06x}:{pid:#06x}",
                "product": p.product or "",
                "usb_serial": serial,
                "foreign": mac in FOREIGN_MACS,
            }
        )
    return out


@bench_lock.cli_guard
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", nargs="?")
    parser.add_argument("--json", action="store_true")
    parser.add_argument(
        "--confirm-purple",
        action="store_true",
        help="reset ONLY Purple's rear-hub bridge and check chip MAC",
    )
    args = parser.parse_args()
    if args.confirm_purple and args.board not in (None, "purple"):
        parser.error("--confirm-purple cannot select another board")
    if args.board or args.confirm_purple:
        bench_lock.precheck([args.board or "purple"])
    boards = enumerate_boards()
    if args.board or args.confirm_purple:
        try:
            if args.board and not args.confirm_purple:
                # A printed port feeds a manual upload (quiet-c6, decode-example):
                # drop this session's flash proof first. Never write x_espcars
                # into a foreign holder's entry.
                name = resolve_board(args.board, boards)["name"]
                entry = bench_lock.holder(bench_lock.read())
                if entry["owner"].startswith("espcars/"):
                    bench_lock.record_flash(name, image="unknown")
            # Printing a port is used by shell flash tools: apply the same guard
            # even without a separate --flash option.
            board = mutation_board(args.board or "purple", boards)
        except (ValueError, subprocess.TimeoutExpired) as exc:
            print(str(exc), file=sys.stderr)
            return 1
        print(board["port"])
        return 0
    if args.json:
        print(json.dumps(boards, indent=2))
        return 0

    if not boards:
        print("no bench boards attached")
        return 1

    name_w = max(len(b["name"] or "UNKNOWN") for b in boards)
    port_w = max(len(b["port"]) for b in boards)
    for b in boards:
        name = b["name"] or "UNKNOWN"
        ident = b["mac"] or b["vid_pid"]
        role = ROLES.get(b["name"], "not in HIL.md - identify before flashing")
        print(
            f"{name:<{name_w}}  {b['port']:<{port_w}}  {ident:<17}  @{b['location']:<10}  {role}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
