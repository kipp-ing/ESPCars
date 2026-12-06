#!/usr/bin/env python3
"""Rig v2 selftest: Cyan (PD/C6), Yellow (OBDC5/C5), Purple (TWAI + MCP2515).

One quiet firmware per board; reach -> rail -> xcvr -> bus -> topology -> LIN.
No wiring verdict for a port without a PASS physical transceiver gate.
Never run echo against live stress firmware. See tests/hil/HIL.md.
"""

import argparse
from datetime import UTC, datetime
from pathlib import Path
import re
import subprocess
import sys
import time

from esptool.reset import HardReset
import serial

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_lock
import hil_flash
from ports import CHIPS, enumerate_boards, mutation_board, resolve_board
from topology import PORT_BUS, expect_problems

REPO = Path(__file__).resolve().parents[2]
REPORT = REPO / "tests/hil/BENCH-STATE.md"
ESPHOME = REPO / ".venv/bin/esphome"
PROFILES = {
    "cyan": {"config": "selftest-master.yaml", "loose": []},
    "yellow": {"config": "selftest-yellow.yaml", "loose": []},
    "purple": {"config": "selftest-purple.yaml", "loose": []},
}
TARGET = ["cyan.bus0=yellow.bus0", "yellow.bus1=purple.bus0", "purple.bus1=cyan.bus1"]

BENCH_V = re.compile(r"\[bench:\d+\]:\s+v1 node=(\S+)")
BENCH_GATE = re.compile(r"\[bench:\d+\]:\s+gate=(\S+)\s+state=(\S+)\s+detail=(\S*)")
# `first_broken=` on a FAIL, `first_unproven=` on an INCONCLUSIVE — both name
# the gate to go and look at, so both parse into the same slot.
BENCH_VERDICT = re.compile(
    r"\[bench:\d+\]:\s+verdict=(\S+)\s+first_(?:broken|unproven)=(\S+)"
)
TOPO_LINE = re.compile(r"\[topo:\d+\]:\s+(\S+)\s+<-\s+(.*)")
HEARD = re.compile(r"(\w+)\.bus(\d)(?:\s+\((\d+) ms\))?(\s+SAME-WIRE|\s+ECHO)?")
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def slot_of(board, port_id):
    bus = PORT_BUS.get((board, port_id))
    return None if bus is None else f"{board}.bus{bus}"


def flash(name, profile):
    """Resolve and authorize each upload, including Purple's chip-MAC check."""
    return hil_flash.flash(name, "tests/hil/" + profile["config"]) == 0


def _pulse_en(port, uses_usb):
    """esptool's own hard-reset sequence, without a ROM handshake (~0.5 s)."""
    bench_lock.require_port(port)
    ser = serial.Serial()
    ser.port = port
    ser.dtr = False  # cleared BEFORE open(), so opening does not reset by itself
    ser.rts = False
    ser.open()
    try:
        HardReset(ser, uses_usb=uses_usb)()
    finally:
        ser.close()


def reset_all(names):
    """Reset ONLY owned, uniquely resolved boards, as one tight burst.

    Every identity (Purple's chip-MAC confirmation included, which itself resets
    Purple) is settled FIRST; only then are the boards pulsed back to back. The
    boot skew must stay well below the beacon hold-off (topology_tx.yaml): a board
    that boots early transmits unacknowledged frames back to back on its two-node
    segment, and a later board's GPIO echo then finds no idle window and reads
    INDETERMINATE. Measured 2026-12-06 with one esptool run per board in sequence.
    """
    bench_lock.precheck(names)
    failed, authorized = [], []
    for name in names:
        try:
            authorized.append((name, mutation_board(name)))
        except (ValueError, subprocess.TimeoutExpired):
            # Keep the reach row and continue measuring the rest of the cast.
            failed.append(name)
    for name, board in authorized:
        try:
            _pulse_en(board["port"], uses_usb=CHIPS[name] != "esp32")
        except (OSError, serial.SerialException, ValueError):
            failed.append(name)
    return failed


def board_port(name):
    bench_lock.precheck([name])
    board = resolve_board(name)
    bench_lock.require_held(board["name"])
    return board["port"]


def result_passes(name, result):
    """Missing measurements or a missing verdict must never produce green."""
    gates, _topo, verdict = result
    required = {"rail", "bus", "lin", "sd"}
    required |= {f"xcvr.{port}" for (board, port) in PORT_BUS if board == name}
    if name == "cyan":
        required.add("lin.selftest")
    if not required <= gates.keys() or verdict != ("PASS", "none"):
        return False
    allowed_skip = {"sd"} | ({"rail", "lin"} if name == "yellow" else set())
    return all(
        state == "PASS" or (key in allowed_skip and state == "SKIP")
        for key, (state, _detail) in gates.items()
    )


def wiring_problems(results, full=True):
    """Only qualified ports contribute evidence, including peer references."""
    qualified = {}
    for name, (gates, topo, _verdict) in results.items():
        if gates.get("rail", ("",))[0] not in (
            {"PASS", "SKIP"} if name == "yellow" else {"PASS"}
        ):
            continue
        for port, info in topo.items():
            slot = slot_of(name, port)
            if slot and gates.get(f"xcvr.{port}", ("",))[0] == "PASS":
                qualified[slot] = info
    parsed = {
        slot: {"heard": [{"slot": peer} for peer in info["heard"] if peer in qualified]}
        for slot, info in qualified.items()
    }
    problems = expect_problems(parsed, TARGET) if full else []
    for slot, info in qualified.items():
        if info["flags"]:
            problems.append(f"{slot}: {' '.join(info['flags'])}")
        if not parsed[slot]["heard"]:
            problems.append(
                f"{slot}: no qualified peer; read the gates before judging a wire"
            )
    return problems


def capture(port, seconds, sink):
    """Read one console for `seconds`, appending de-ANSI'd lines to `sink`.

    DTR/RTS are cleared BEFORE open on purpose: on the C6's USB-Serial-JTAG they
    are the boot-mode controls and macOS asserts both on open, which can park
    the chip in the ROM download stub — a board that then looks dead on a bench
    that is in fact fine. Same guard as topology.py and verify.py.
    """
    try:
        bench_lock.require_port(port)
    except ValueError as e:  # renumbered away since main resolved it: a failed open
        sink.append(f"!! could not open {port}: {e}")
        return
    try:
        s = serial.Serial()
        s.port = port
        s.baudrate = 115200
        s.timeout = 1
        s.dtr = False
        s.rts = False
        s.open()
    except Exception as e:  # noqa: BLE001 - a dead port must not kill the run
        sink.append(f"!! could not open {port}: {e}")
        return
    end = time.time() + seconds
    try:
        while time.time() < end:
            line = s.readline()
            if line:
                sink.append(ANSI.sub("", line.decode("utf8", "replace")).rstrip())
    finally:
        s.close()


def parse(lines):
    """Pull the gate table and the last `[topo]` line per port out of a console."""
    gates, topo, verdict = {}, {}, None
    for ln in lines:
        m = BENCH_GATE.search(ln)
        if m:
            gates[m.group(1)] = (m.group(2), m.group(3))
            continue
        m = BENCH_VERDICT.search(ln)
        if m:
            verdict = (m.group(1), m.group(2))
            continue
        m = TOPO_LINE.search(ln)
        if m:
            port, rest = m.group(1), m.group(2)
            # Keep the LAST line per port: the newest window is current truth.
            heard, flags = [], []
            if not rest.startswith("nothing"):
                for h in HEARD.finditer(rest):
                    heard.append(f"{h.group(1)}.bus{h.group(2)}")
                    if h.group(4):
                        flags.append(h.group(4).strip())
            topo[port] = {"heard": heard, "flags": flags}
    return gates, topo, verdict


@bench_lock.cli_guard
def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--board", action="append", help="bench name; repeatable. Default: all known"
    )
    ap.add_argument("--mac", action="append", help="select by MAC instead of name")
    ap.add_argument("--port", action="append", help="select by USB device path")
    ap.add_argument(
        "--seconds",
        type=float,
        default=35.0,
        help="console capture window (default 35; the report is on a 10 s cadence)",
    )
    ap.add_argument(
        "--no-flash", action="store_true", help="read what is already running"
    )
    ap.add_argument("--report", type=Path, default=REPORT)
    args = ap.parse_args()

    selectors = (args.board or []) + (args.mac or []) + (args.port or [])
    bench_lock.precheck(selectors or list(PROFILES))
    attached = enumerate_boards()
    try:
        # Default is the required cast, NOT just whatever happened to enumerate.
        targets = (
            sorted({resolve_board(want, attached)["name"] for want in selectors})
            if selectors
            else list(PROFILES)
        )
        if any(name not in PROFILES for name in targets):
            raise ValueError("no selftest profile for this board")
    except ValueError as exc:
        ap.error(str(exc))
    records = bench_lock.require_held(*targets)
    if args.no_flash:
        for name in targets:
            expected = "tests/hil/" + PROFILES[name]["config"]
            if records[bench_lock.board_id(name)].get("image") != expected:
                raise bench_lock.LockError(
                    f"{name}: reflash {expected} in this session before --no-flash"
                )
    unreachable = {}
    ready = []
    for name in targets:
        try:
            resolve_board(name, attached)
            if not args.no_flash and not flash(name, PROFILES[name]):
                unreachable[name] = (
                    "flash failed",
                    "restore this board's reach before interpreting any bus",
                )
            else:
                ready.append(name)
        except (ValueError, subprocess.TimeoutExpired) as exc:
            unreachable[name] = ("identity/reach failed", str(exc))
    if ready and not args.no_flash:
        # Cold Cyan needs its normal main loop to negotiate PD. Early echo is
        # re-run only AFTER a measured 12V rail, not inferred from a contract log.
        if "cyan" in ready:
            power = []
            capture(board_port("cyan"), 22, power)
            rail = parse(power)[0].get("rail", ("MISSING", ""))
            if rail[0] != "PASS":
                print(
                    "Cyan rail did not pass: inspect PD supply before any CAN result",
                    file=sys.stderr,
                )
        for name in reset_all(ready):
            unreachable[name] = (
                "reset failed",
                "recover reach and rerun the quiet selftest",
            )
        ready = [name for name in ready if name not in unreachable]
    targets, skipped = ready, []
    sinks, threads = {}, []
    for name in targets:
        # Re-resolve after reset/renumber; disappearance is reach, not an abort.
        try:
            port = board_port(name)
        except ValueError as exc:
            unreachable[name] = ("disappeared before capture", str(exc))
            continue
        sinks[name] = []
        t = bench_lock.HardwareThread(
            target=capture, args=(port, args.seconds, sinks[name])
        )
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    bench_lock.check_threads(threads)

    results = {n: parse(lines) for n, lines in sinks.items()}
    loose = {
        slot_of(n, port)
        for n in targets
        for port in (PROFILES[n].get("loose") or [])
        if slot_of(n, port)
    }
    text = render(
        results,
        skipped,
        loose,
        unreachable,
        did_flash=not args.no_flash,
        invocation=sys.argv[1:],
    )
    print(text)
    args.report.write_text(text)
    try:
        shown = args.report.relative_to(REPO)
    except ValueError:
        shown = args.report  # --report may point anywhere
    print(f"\nwritten to {shown}")

    failed = any(not result_passes(name, result) for name, result in results.items())
    problems = wiring_problems(results, full=not selectors)
    for problem in problems:
        print(f"INDETERMINATE/FAIL: {problem}", file=sys.stderr)
    return 1 if (failed or problems or unreachable or not results) else 0


def render(
    results,
    skipped,
    loose=frozenset(),
    unreachable=None,
    did_flash=True,
    invocation=None,
):
    """Build the report. Ordering is the product here, not decoration."""
    now = datetime.now(UTC).astimezone().strftime("%Y-%m-%d %H:%M:%S %Z")
    # The header carries the exact invocation, because this file is tracked and a later,
    # narrower run overwrites an earlier, fuller one — which is fine exactly as long as the
    # report says so itself. A --no-flash overwrite cost a good report once (restored from
    # git); the header is what stops a stale or partial report from implying authority.
    argv = " ".join(invocation or [])
    cmd = "script/hil/selftest.py" + (f" {argv}" if argv else "")
    out = [
        "# Bench state",
        "",
        f"Measured {now} by `{cmd}`. Regenerate rather than edit.",
        "",
    ]
    caveats = []
    if invocation and any(a in ("--board", "--mac", "--port") for a in invocation):
        caveats.append(
            "**Partial run** — boards not selected were not measured. Their state "
            "here is absent, not passing."
        )
    if not did_flash:
        caveats.append(
            "**`--no-flash`** — this read whatever firmware was already running, "
            "which may not be the selftest firmware; a gate can FAIL or read "
            "INDETERMINATE for that reason alone, and this report may say less "
            "than the one it overwrote (`git diff` before trusting it)."
        )
    for c in caveats:
        out += [c, ""]
    out += [
        "**Read the gates before the wiring.** Each gate is a precondition for the",
        "one below it. An unpowered CAN transceiver reproduces every symptom of",
        "broken wiring — no echo, no ACK, TEC to bus-off, nothing received — so a",
        "topology line from a board whose `xcvr` gate failed is not evidence about",
        "cabling and is reported as INDETERMINATE here on purpose.",
        "",
        "| gate | proves |",
        "|---|---|",
        "| `reach` | the board can be talked to at all — it accepted a flash. Above every gate below it: an unreachable board has no measurements, only a recovery. |",
        "| `rail` | Cyan GPIO6 x10.8673 after GPIO7 high and PD negotiation; Purple GPIO36 x11. Yellow n/a: USB only, KL30 unconnected; AWAKE GPIO9 asserted before probes. |",
        "| `xcvr.<port>` | Native ports: GPIO TXD/RXD echo. Purple MCP2515: bounded 300ms fault-confinement test, ABAT then reset; no partner needed. |",
        "| `bus` | Error counter movement / TEC / REC after echo, with missing measurements unproven. |",
        "| `lin` | Cyan master and Purple LIN0 slave, checksum-clean frames. Yellow n/a. |",
        "| `lin.selftest` | Cyan only: schedule answered on time. |",
        "| `sd` | n/a in R1; Cyan GPIO21/22 are exclusively PD I2C. |",
        "",
    ]

    if skipped:
        out += ["## Not tested", ""]
        out += [f"- **{n}** — {why}" for n, why in skipped]
        out.append("")

    if unreachable:
        out += [
            "## Unreachable — no gate below this was measured",
            "",
            "These boards would not accept a flash, so nothing further about them",
            "is known. `ports.py` still lists them: it reads the MAC off the USB",
            "descriptor, which the serial peripheral answers whether or not the",
            "core is executing. Recover them, then re-run.",
            "",
            "| board | state | recovery |",
            "|---|---|---|",
        ]
        out += [
            f"| **{n}** | {state} | {fix} |"
            for n, (state, fix) in sorted(unreachable.items())
        ]
        out.append("")

    out += [
        "## Gates",
        "",
        "| board | reach | rail | xcvr | bus | lin | sd | verdict |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for name, (state, _fix) in sorted((unreachable or {}).items()):
        out.append(
            f"| **{name}** | FAIL ({state}) | — | — | — | — | — | "
            f"**FAIL** (first broken: `reach`) |"
        )
    for name, (gates, _topo, verdict) in sorted(results.items()):
        if not gates:
            why = (
                "took the flash, then said nothing"
                if did_flash
                else "no `[bench]` line — is selftest.yaml the running firmware?"
            )
            out.append(
                f"| **{name}** | {'PASS' if did_flash else 'n/a'} | — | — | — | — | — | "
                f"**SILENT — {why}** |"
            )
            continue
        xc = " / ".join(
            f"{k.split('.', 1)[1]}:{v[0]}"
            for k, v in sorted(gates.items())
            if k.startswith("xcvr.")
        )
        v = f"**{verdict[0]}**" if verdict else "**—**"
        if verdict and verdict[1] != "none":
            word = "first broken" if verdict[0] == "FAIL" else "unproven"
            v += f" ({word}: `{verdict[1]}`)"
        sd = gates.get("sd", ("—", ""))
        sd_cell = sd[0] if sd[0] != "SKIP" else "n/a"
        if sd[1]:
            sd_cell += f" ({sd[1]})"
        # lin.selftest rides in the lin cell: it is the same subsystem, and a
        # column that is empty on every board but one is wasted width.
        lin_cell = gates.get("lin", ("—",))[0]
        if lin_cell == "SKIP":
            lin_cell = "n/a"
        rail_state = gates.get("rail", ("—",))[0]
        rail_cell = "n/a" if rail_state == "SKIP" else rail_state
        if "lin.selftest" in gates:
            lin_cell += f" (+selftest {gates['lin.selftest'][0]})"
        out.append(
            f"| **{name}** | {'PASS' if did_flash else 'n/a'} | {rail_cell} "
            f"({gates.get('rail', ('', '—'))[1]}) | {xc or '—'} | "
            f"{gates.get('bus', ('—',))[0]} | {lin_cell} | {sd_cell} | {v} |"
        )
    out.append("")

    # Topology, but only from ports that earned the right to be believed.
    hears, muted = {}, []
    for name, (gates, topo, _v) in sorted(results.items()):
        for port_id, info in sorted(topo.items()):
            slot = slot_of(name, port_id)
            if slot is None:
                continue
            gate = gates.get(f"xcvr.{port_id}", ("SKIP", ""))[0]
            rail = gates.get("rail", ("MISSING",))[0]
            rail_good = rail == "PASS" or (name == "yellow" and rail == "SKIP")
            if gate != "PASS" or not rail_good:
                muted.append((slot, port_id, f"{gate}, rail={rail}"))
                continue
            hears[slot] = info

    # A peer named in a qualified report still needs its OWN gates to qualify.
    qualified = set(hears)
    hears = {
        slot: {**info, "heard": [peer for peer in info["heard"] if peer in qualified]}
        for slot, info in hears.items()
    }

    out += ["## Wiring", ""]
    if muted:
        out += [
            "These ports are **excluded** from the wiring picture — their transceiver",
            "gate did not pass, so what they did or did not hear says nothing about",
            "the cable:",
            "",
        ]
        out += [f"- `{s}` (`{p}`) — xcvr gate {g}" for s, p, g in muted]
        out.append("")

    if not hears:
        out += [
            "No port qualified. Fix the gates above before looking at any wire.",
            "",
        ]
    else:
        heard_by = {s: [] for s in hears}
        for s, info in hears.items():
            for peer in info["heard"]:
                heard_by.setdefault(peer, []).append(s)
        out += ["| port | hears | heard by |", "|---|---|---|"]
        for s in sorted(hears):
            h = ", ".join(f"`{x}`" for x in hears[s]["heard"]) or "— nothing —"
            hb = (
                ", ".join(f"`{x}`" for x in sorted(heard_by.get(s, []))) or "— nobody —"
            )
            flags = " ".join(hears[s]["flags"])
            out.append(f"| `{s}`{' **' + flags + '**' if flags else ''} | {h} | {hb} |")
        out.append("")

        # Segments = connected components of "can hear".
        seen, segments = set(), []
        for s in sorted(hears):
            if s in seen:
                continue
            comp, stack = set(), [s]
            while stack:
                cur = stack.pop()
                if cur in comp:
                    continue
                comp.add(cur)
                stack += [
                    p for p in hears.get(cur, {}).get("heard", []) if p not in comp
                ]
                stack += [p for p in heard_by.get(cur, []) if p not in comp]
            seen |= comp
            segments.append(sorted(comp))
        out += ['Segments measured (connected components of "can hear"):', ""]
        for i, comp in enumerate(segments, 1):
            out.append(
                f"{i}. "
                + (
                    " ↔ ".join(f"`{c}`" for c in comp)
                    if len(comp) > 1
                    else f"`{comp[0]}` — isolated"
                )
            )
        out.append("")

        problems, expected = [], []
        for s in sorted(hears):
            h, hb = hears[s]["heard"], heard_by.get(s, [])
            if not h and not hb:
                if s in loose:
                    expected.append(
                        f"`{s}` is isolated — declared loose in PROFILES, so this is the expected state."
                    )
                else:
                    problems.append(
                        f"`{s}` hears nobody and is heard by nobody. Its local gates passed; confirm the target topology without inferring a wiring cause."
                    )
            elif not hb:
                problems.append(
                    f"`{s}` hears others but nobody hears it — no bidirectional evidence; consult gates."
                )
            elif not h:
                problems.append(
                    f"`{s}` is heard but hears nothing — no bidirectional evidence; consult gates."
                )
            if hears[s]["flags"]:
                problems.append(
                    f"`{s}` reports {' '.join(hears[s]['flags'])} — two ports on one physical wire."
                )
        if problems:
            out += ["### Problems", ""] + [f"- {p}" for p in problems] + [""]
        else:
            out += [
                (
                    "No unexpected wiring problems: every qualified port either "
                    "hears someone and is heard by someone, or is declared loose."
                ),
                "",
            ]
        if expected:
            out += ["### Expected loose", ""] + [f"- {e}" for e in expected] + [""]

    return "\n".join(out)


if __name__ == "__main__":
    sys.exit(main())
